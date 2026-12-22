#include "port/port.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "nitro/fs.h"
#include "nitro/os.h"
#include "port/databin.h"
#include "port/log.h"
#include "port/path.h"
#include "port/platform.h"
#include "port_internal.h"

#define CONFIG_FILE "rh_port.ini"

static struct {
    BOOL initialized;
    BOOL running;
    PortConfig cfg;
    Compositor compositor;
    CompositorFrame frame;
    u16 fb[PORT_SCREEN_COUNT][PORT_SCREEN_W * PORT_SCREEN_H];
    const u16 *tv; /* the tv screen (Port_SetTvFrame), tvW x tvH pixels */
    int tvW, tvH;
    PortHostInput input;
    PortTouch touch;
    u64 frameCount;
    u64 nextFrameNs;
    PortVBlankHook hook;
    void *hookUser;
    int screenshotCount;
    int tvScaleMax; /* Port_SetTvScaleMax (0: the default, 2) */
    BOOL pauseMenu; /* the caller handles the menu hotkey (Port_SetPauseMenu) */
#ifdef PORT_PC
    PortPresentHook presentHook;
    u64 vblankPresentNs; /* when this frame's V-blank picture was presented */
    u64 runNs;           /* average time to make a frame */
    u64 paceEndNs;       /* when the last wait for a frame ended */
    double shownNs;      /* with vsync: display time of the last picture (PresentFrac) */
    u64 tickNs;          /* without vsync: when to show the next picture (WaitTick) */
    u32 presentsBetween; /* RH_PRESENTLOG: interpolated pictures presented since the last line */
#else
    u32 refreshTurn; /* the display refresh at which the current frame began (PaceToRefresh) */
    BOOL onRefresh;  /* frames are timed by the display's refreshes */
    u32 pictureTurn; /* refreshTurn of the frame being presented (Port_PictureTurn) */
    BOOL pictureTimed;
#endif
} sPort;

#ifdef PORT_PC
/* Port_SetTvSideMax (0: no wide tv screen). Outside sPort because it may be set before Port_Init. */
static int sTvSideMax;
#endif

/* Width of the tv screen that the window is fitted to: 320, or wider with the aspect setting. */
static int TvContentW(void) {
#ifdef PORT_PC
    return 320 + 2 * Port_GetTvSide();
#else
    return 320;
#endif
}

static void UpdateTvWidth(void) {
#ifdef PORT_PC
    sPort.compositor.tvWidth = TvContentW();
#endif
}

/* ---- Config ---- */

void Port_DefaultConfig(PortConfig *cfg) {
    memset(cfg, 0, sizeof(*cfg));
    cfg->layout = COMPOSITOR_LAYOUT_STACKED;
    cfg->mainScreen = PORT_SCREEN_TOP;
    cfg->scale = 2;
    cfg->tvScale = 1;
    cfg->frameNs = PORT_DS_FRAME_NS;
    cfg->renderer = PORT_RENDERER_HARDWARE;
    cfg->textureFilter = PORT_TEXFILTER_WORLD;
    cfg->internalScale = 0;
    cfg->overlayVisible = TRUE;
    cfg->downsample = 1;
    cfg->volume = cfg->musicVolume = cfg->sfxVolume = 100;
#ifdef PORT_PC
    cfg->stateSlot = 1;
    cfg->guardBand = TRUE;
    cfg->autosave = TRUE;
    cfg->autosaveMax = PORT_AUTOSAVE_DEFAULT;
#endif
#ifdef PORT_XBOX_BUTTONS_DEFAULT
    cfg->xboxButtons = TRUE;
#endif
    Port_DefaultBindings(&cfg->bind, cfg->xboxButtons);
}

/* ---- Bindings ---- */

static const struct {
    const char *name, *label;
    u32 bit;
    const char *key[PORT_BIND_SLOTS], *pad[PORT_BIND_SLOTS];
} kActions[PORT_ACT_COUNT] = {
    {"a", "A", PORT_KEY_A, {"X", ""}, {"b", ""}},
    {"b", "B", PORT_KEY_B, {"Z", ""}, {"a", ""}},
    {"x", "X", PORT_KEY_X, {"S", ""}, {"y", ""}},
    {"y", "Y", PORT_KEY_Y, {"A", ""}, {"x", ""}},
    {"l", "L", PORT_KEY_L, {"Q", ""}, {"leftshoulder", "lefttrigger"}},
    {"r", "R", PORT_KEY_R, {"W", ""}, {"rightshoulder", "righttrigger"}},
    {"start", "Start", PORT_KEY_START, {"Return", ""}, {"start", ""}},
    {"select", "Select", PORT_KEY_SELECT, {"Right Shift", "Backspace"}, {"back", ""}},
    {"up", "Up", PORT_KEY_UP, {"Up", ""}, {"dpup", ""}},
    {"down", "Down", PORT_KEY_DOWN, {"Down", ""}, {"dpdown", ""}},
    {"left", "Left", PORT_KEY_LEFT, {"Left", ""}, {"dpleft", ""}},
    {"right", "Right", PORT_KEY_RIGHT, {"Right", ""}, {"dpright", ""}},
    {"menu", "Pause menu", PORT_HOTKEY_MENU, {"Escape", ""}, {"back+start", ""}},
    {"save_state", "Save state", PORT_HOTKEY_SAVE_STATE, {"F5", ""}, {"", ""}},
    {"load_state", "Load state", PORT_HOTKEY_LOAD_STATE, {"F7", ""}, {"", ""}},
    {"prev_slot", "Previous quick slot", PORT_HOTKEY_PREV_SLOT, {"F8", ""}, {"", ""}},
    {"next_slot", "Next quick slot", PORT_HOTKEY_NEXT_SLOT, {"F9", ""}, {"", ""}},
    {"fast_forward", "Fast forward", 0, {"Tab", ""}, {"", ""}},
    {"fullscreen", "Fullscreen", PORT_HOTKEY_FULLSCREEN, {"F11", ""}, {"", ""}},
    {"screenshot", "Screenshot", PORT_HOTKEY_SCREENSHOT, {"F12", ""}, {"", ""}},
    {"next_layout", "Next display mode", PORT_HOTKEY_NEXT_LAYOUT, {"F1", ""}, {"guide", ""}},
    {"toggle_inset", "Single screen: inset", PORT_HOTKEY_TOGGLE_OVERLAY, {"F2", ""}, {"rightstick", ""}},
    {"swap_screens", "Single screen: swap", PORT_HOTKEY_SWAP_SCREENS, {"F3", ""}, {"leftstick", ""}},
    {"resolution", "Next resolution", PORT_HOTKEY_TV_HIRES, {"F4", ""}, {"", ""}},
    {"renderer", "Switch renderer", PORT_HOTKEY_RENDERER, {"F6", ""}, {"", ""}},
    {"screenshot_native", "Screenshot (internal resolution)", PORT_HOTKEY_SCREENSHOT_NATIVE, {"F10", ""}, {"", ""}},
};

u32 Port_ActionBit(PortAction a) { return (unsigned)a < PORT_ACT_COUNT ? kActions[a].bit : 0; }
const char *Port_ActionName(PortAction a) { return (unsigned)a < PORT_ACT_COUNT ? kActions[a].name : ""; }
const char *Port_ActionLabel(PortAction a) { return (unsigned)a < PORT_ACT_COUNT ? kActions[a].label : ""; }

void Port_DefaultFaceBindings(PortBindings *b, BOOL xbox) {
    /* Nintendo layout: buttons by position, A on the right. Xbox layout: A and B by label. The
     * game's X stays the top button and its Y the left one in both (port/rt/xbox_buttons.c
     * relabels them). SDL names buttons by their Xbox position. */
    static const char *const nintendo[4] = {"b", "a", "y", "x"}, *const xboxNames[4] = {"a", "b", "y", "x"};
    int i;
    for (i = 0; i < 4; i++) {
        snprintf(b->pad[PORT_ACT_A + i][0], PORT_BIND_NAME, "%s", xbox ? xboxNames[i] : nintendo[i]);
        b->pad[PORT_ACT_A + i][1][0] = '\0';
    }
}

void Port_DefaultBindings(PortBindings *b, BOOL xbox) {
    int a, k;
    for (a = 0; a < PORT_ACT_COUNT; a++) {
        for (k = 0; k < PORT_BIND_SLOTS; k++) {
            snprintf(b->key[a][k], PORT_BIND_NAME, "%s", kActions[a].key[k]);
            snprintf(b->pad[a][k], PORT_BIND_NAME, "%s", kActions[a].pad[k]);
        }
    }
    Port_DefaultFaceBindings(b, xbox);
}

/* Parses "X, Backspace" into the slots. "none" leaves a slot unbound. */
static void ParseBind(char slots[PORT_BIND_SLOTS][PORT_BIND_NAME], const char *v) {
    int k;
    for (k = 0; k < PORT_BIND_SLOTS; k++) {
        const char *e = v ? strchr(v, ',') : NULL;
        size_t n = v ? (e ? (size_t)(e - v) : strlen(v)) : 0;
        while (n > 0 && v[0] == ' ') { v++; n--; }
        while (n > 0 && v[n - 1] == ' ') n--;
        if (n >= PORT_BIND_NAME) n = PORT_BIND_NAME - 1;
        if (v) memcpy(slots[k], v, n);
        slots[k][n] = '\0';
        if (v && strcmp(slots[k], "none") == 0) slots[k][0] = '\0';
        v = e ? e + 1 : NULL;
    }
}

static char sConfigPath[1024] = CONFIG_FILE;
#ifdef PORT_PC
static char sShotDir[1024]; /* folder for screenshots ("": the current directory) */
void Port_SetScreenshotDir(const char *dir) { snprintf(sShotDir, sizeof(sShotDir), "%s", dir); }
#endif

#ifdef PORT_PC
#define HELP_DS_ROUNDING                                                                         \
    "  --ds-rounding 0|1 3D rounded as the DS rounds it: matrices in 4.12, vertices on\n"        \
    "                    whole pixels, slow camera moves wobble (default 0: finer)\n"        \
    "  --aspect A        tv layout: 4:3 (default), 16:9, 21:9 or auto (the window's shape); the\n"     \
    "                    field, battles and world map show more at the sides, menus stay 4:3\n"  \
    "  --language L      the menus: en, es or auto (default: the system's)\n"               \
    "  --ui U            a wide tv layout's HUD: standard (default: the middle 4:3) or\n"         \
    "                    expanded (at the edges of the wide view)\n"       \
    "  --frame-rate N    hardware renderer: N frames a second (60, 120, 144...), the 3D\n"    \
    "                    interpolated between the game's; display: the display's rate;\n"    \
    "                    0 (default): the game's own\n"
#else
#define HELP_DS_ROUNDING
#endif
void Port_PrintUsage(const char *exe) {
    fprintf(stderr,
            "usage: %s [options]\n"
            "  --rom FILE        the Radiant Historia (USA) ROM: start the game without the launcher\n"
            "  --build-game      (a release) translate the ROM's program for this computer and stop\n"
            "  --data DIR        ROM file root (folder holding Data/ and Snd/); also RH_DATA_DIR\n"
            "  --config FILE     settings file (default %s)\n"
            "  --layout NAME     stacked | side | single | tv (640x480 single screen)\n"
            "  --hires           tv layout: render at 640x480 (3D at full detail), not 320x240 at 2x\n"
            "                    (software renderer; the hardware one has --internal-scale)\n"
            "  --renderer NAME   opengl (OpenGL 3.3, the default), vulkan, direct3d (Direct3D 11,\n"
            "                    Windows) or software; one not to be had here: the next\n"
            "  --api NAME        hardware renderer: opengl (the default), vulkan or direct3d\n"
            "                    (--renderer takes these names too)\n"
            "  --show-fps        the pictures shown a second, in a corner of the window\n"
            "  --fsr 0|1|2       hardware renderer: the 3D rendered smaller and scaled up with\n"
            "                    AMD FSR: 1 quality (1.5 times a side), 2 performance (2 times)\n"
            "  --fsr-version auto|1  auto: FSR 4 or 3.1 where there is (--api vulkan, AMD's\n"
            "                    libraries beside the program), else FSR 1; 1: FSR 1\n"
            "  --internal-scale N  hardware renderer: 3D at N times the DS or tv resolution\n"
            "                    (1-8; default 0: from the window's height)\n"
            "  --texture-filter 0|1|2  3D textures filtered bilinear: 0 none, 1 the world's\n"
            "                    repeating ones (default; sprites stay sharp), 2 every 3D\n"
            "                    texture; either renderer, the 2D never\n"
            HELP_DS_ROUNDING
            "  --main top|bottom screen shown full-size in the single layout\n"
            "  --scale N         initial window size, x DS resolution (default 2)\n"
            "  --fullscreen      start fullscreen\n"
            "  --integer-scale   scale by whole multiples only\n"
            "  --linear          bilinear filtering instead of sharp pixels\n"
            "  --vsync           sync presents to the display\n"
            "  --rate ds|60      frame rate: DS (59.83 Hz, default) or 60 Hz\n"
            "  --frames N        quit after N frames\n"
            "  --resolution N    1, 2, 3 x the DS or tv resolution, or auto (from the window)\n"
            "  --downsample N    render at N x the resolution and filter down (1, 2, 4)\n"
            "                    (both: the software renderer in the tv layout only)\n"
            "The settings file takes the same names without dashes, one key=value per line.\n"
            "Keys: arrows=D-pad, X=A, Z=B, S=X, A=Y, Q=L, W=R, Enter=Start, RShift=Select,\n"
            "      mouse=touch (bottom screen), F1 next layout, F2 toggle inset, F3 swap screens,\n"
            "      F4 resolution (rh_pc), F5/F7 save/load state (rh_pc),\n"
            "      F6 switch renderer (rh_pc),\n"
            "      F11/Alt+Enter fullscreen, F12 screenshot (F10 at the internal resolution), Tab fast forward,\n"
            "      Esc quit (rh_pc: the pause menu; keys are rebound in its settings).\n",
            exe, sConfigPath);
}

static BOOL ParseBool(const char *v) {
    return v == NULL || strcmp(v, "1") == 0 || strcmp(v, "true") == 0 || strcmp(v, "yes") == 0 ||
           strcmp(v, "on") == 0;
}

/* Applies one setting. Returns 0 if unknown, 1 if a flag, 2 if it used the value. */
static int ApplySetting(PortConfig *cfg, const char *key, const char *value) {
    if (strcmp(key, "data") == 0 || strcmp(key, "data_dir") == 0) {
        if (value == NULL) return 0;
        snprintf(cfg->dataRoot, sizeof(cfg->dataRoot), "%s", value);
        return 2;
    }
    if (strcmp(key, "layout") == 0) {
        if (value == NULL) return 0;
        if (!Compositor_ParseLayout(value, &cfg->layout)) Port_Log("unknown layout '%s'\n", value);
        return 2;
    }
    if (strcmp(key, "main") == 0) {
        if (value == NULL) return 0;
        cfg->mainScreen = strcmp(value, "bottom") == 0 ? PORT_SCREEN_BOTTOM : PORT_SCREEN_TOP;
        return 2;
    }
    if (strcmp(key, "scale") == 0) {
        if (value == NULL) return 0;
        cfg->scale = atoi(value);
        if (cfg->scale < 1) cfg->scale = 1;
        return 2;
    }
    if (strcmp(key, "rate") == 0) {
        if (value == NULL) return 0;
        cfg->frameNs = strcmp(value, "60") == 0 ? PORT_60HZ_FRAME_NS : PORT_DS_FRAME_NS;
        return 2;
    }
    if (strcmp(key, "frames") == 0) {
        if (value == NULL) return 0;
        cfg->maxFrames = atol(value);
        return 2;
    }
    if (strcmp(key, "fullscreen") == 0) { cfg->fullscreen = ParseBool(value); return 1; }
    if (strcmp(key, "integer-scale") == 0 || strcmp(key, "integer_scale") == 0) {
        cfg->integerScale = ParseBool(value);
        return 1;
    }
    if (strcmp(key, "linear") == 0) { cfg->linearFilter = ParseBool(value); return 1; }
    if (strcmp(key, "hires") == 0) { cfg->tvScale = ParseBool(value) ? 2 : 1; return 1; }
    if (strcmp(key, "vsync") == 0) { cfg->vsync = ParseBool(value); return 1; }
    if (strcmp(key, "renderer") == 0) {
        if (value == NULL) return 0;
        /* A renderer's name sets the api too. "hardware", an older value, keeps the api setting. */
        if (strcmp(value, "hardware") == 0) {
            cfg->renderer = PORT_RENDERER_HARDWARE;
        } else if (strcmp(value, "gl") == 0 || strcmp(value, "opengl") == 0) {
            cfg->renderer = PORT_RENDERER_HARDWARE;
            cfg->api = 0;
        } else if (strcmp(value, "vulkan") == 0) {
            cfg->renderer = PORT_RENDERER_HARDWARE;
            cfg->api = 1;
        } else if (strcmp(value, "direct3d") == 0 || strcmp(value, "d3d") == 0 || strcmp(value, "d3d11") == 0) {
            cfg->renderer = PORT_RENDERER_HARDWARE;
            cfg->api = 2;
        } else if (strcmp(value, "software") == 0 || strcmp(value, "soft") == 0) {
            cfg->renderer = PORT_RENDERER_SOFTWARE;
        } else {
            Port_Log("unknown renderer '%s' (software, opengl, vulkan or direct3d)\n", value);
        }
        return 2;
    }
    if (strcmp(key, "texture_filter") == 0 || strcmp(key, "texture-filter") == 0) {
        if (value == NULL) return 0;
        /* 0: off, 1: the world's repeating textures, 2: every 3D texture. Other true values mean 1. */
        cfg->textureFilter = strcmp(value, "2") == 0 || strcmp(value, "all") == 0 ? PORT_TEXFILTER_ALL
                             : ParseBool(value)                                  ? PORT_TEXFILTER_WORLD
                                                                                 : PORT_TEXFILTER_OFF;
        return 2;
    }
#ifdef PORT_PC
    if (strcmp(key, "ds_rounding") == 0 || strcmp(key, "ds-rounding") == 0) {
        if (value == NULL) return 0;
        cfg->dsRounding = ParseBool(value);
        return 2;
    }
    if (strcmp(key, "guard_band") == 0 || strcmp(key, "guard-band") == 0) {
        if (value == NULL) return 0;
        cfg->guardBand = ParseBool(value);
        return 2;
    }
    if (strcmp(key, "frame_rate") == 0 || strcmp(key, "frame-rate") == 0) {
        int n;
        if (value == NULL) return 0;
        n = atoi(value);
        cfg->frameRate = strcmp(value, "display") == 0 ? PORT_FRAMERATE_DISPLAY
                         : n <= 0                      ? 0
                         : n < 60                      ? 60
                         : n > 1000                    ? 1000
                                                       : n;
        return 2;
    }
    if (strcmp(key, "aspect") == 0) {
        if (value == NULL) return 0;
        if (strcmp(value, "16:9") == 0 || strcmp(value, "16x9") == 0 || strcmp(value, "wide") == 0)
            cfg->aspect = PORT_ASPECT_16_9;
        else if (strcmp(value, "21:9") == 0 || strcmp(value, "21x9") == 0 || strcmp(value, "64:27") == 0 || strcmp(value, "ultrawide") == 0)
            cfg->aspect = PORT_ASPECT_21_9;
        else if (strcmp(value, "auto") == 0)
            cfg->aspect = PORT_ASPECT_AUTO;
        else if (strcmp(value, "4:3") == 0 || strcmp(value, "4x3") == 0)
            cfg->aspect = PORT_ASPECT_4_3;
        else
            Port_Log("unknown aspect '%s' (4:3, 16:9, 21:9 or auto)\n", value);
        return 2;
    }
    if (strcmp(key, "ui") == 0) {
        if (value == NULL) return 0;
        if (strcmp(value, "expanded") == 0 || strcmp(value, "wide") == 0)
            cfg->ui = PORT_UI_EXPANDED;
        else if (strcmp(value, "standard") == 0)
            cfg->ui = PORT_UI_STANDARD;
        else
            Port_Log("unknown ui '%s' (standard or expanded)\n", value);
        return 2;
    }
#endif
    if (strcmp(key, "internal_scale") == 0 || strcmp(key, "internal-scale") == 0) {
        if (value == NULL) return 0;
        cfg->internalScale = atoi(value);
        if (cfg->internalScale < 0) cfg->internalScale = 0;
        if (cfg->internalScale > 8) cfg->internalScale = 8;
        return 2;
    }
    /* rh_pc's settings */
    if (strcmp(key, "rom") == 0) {
        if (value == NULL) return 0;
        snprintf(cfg->rom, sizeof(cfg->rom), "%s", value);
        return 2;
    }
    if (strcmp(key, "resolution") == 0) {
        if (value == NULL) return 0;
        /* Sets the software renderer's tv scale and the hardware renderer's internal scale. */
        cfg->tvScale = strcmp(value, "auto") == 0 ? 0 : atoi(value);
        if (cfg->tvScale < 0) cfg->tvScale = 1;
        cfg->internalScale = cfg->tvScale > 8 ? 8 : cfg->tvScale;
        return 2;
    }
    if (strcmp(key, "downsample") == 0) {
        if (value == NULL) return 0;
        cfg->downsample = atoi(value);
        cfg->downsample = cfg->downsample >= 4 ? 4 : cfg->downsample >= 2 ? 2 : 1;
        return 2;
    }
    if (strcmp(key, "msaa") == 0) {
        int n;
        if (value == NULL) return 0;
        n = atoi(value);
        cfg->msaa = n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 0;
        return 2;
    }
    if (strcmp(key, "fxaa") == 0) { cfg->fxaa = ParseBool(value); return 1; }
    if (strcmp(key, "fsr_version") == 0 || strcmp(key, "fsr-version") == 0) {
        if (value == NULL) return 0;
        cfg->fsrVersion = strcmp(value, "1") == 0;
        return 2;
    }
    if (strcmp(key, "api") == 0) {
        if (value == NULL) return 0;
        cfg->api = strcmp(value, "vulkan") == 0 || strcmp(value, "1") == 0 ? 1
                   : strcmp(value, "direct3d") == 0 || strcmp(value, "d3d") == 0 || strcmp(value, "d3d11") == 0 || strcmp(value, "2") == 0 ? 2 : 0;
        return 2;
    }
    if (strcmp(key, "fsr") == 0) {
        int n;
        if (value == NULL) return 0;
        n = atoi(value);
        cfg->fsr = n < 0 ? 0 : n > 2 ? 2 : n;
        return 2;
    }
    if (strcmp(key, "volume") == 0 || strcmp(key, "music_volume") == 0 || strcmp(key, "sfx_volume") == 0) {
        int v;
        if (value == NULL) return 0;
        v = atoi(value);
        v = v < 0 ? 0 : v > 100 ? 100 : v;
        if (key[0] == 'v') cfg->volume = v;
        else if (key[0] == 'm') cfg->musicVolume = v;
        else cfg->sfxVolume = v;
        return 2;
    }
    if (strcmp(key, "inset") == 0) { cfg->overlayVisible = ParseBool(value); return 1; }
#ifdef PORT_PC
    if (strcmp(key, "show_fps") == 0 || strcmp(key, "show-fps") == 0) { cfg->showFps = ParseBool(value); return 1; }
#endif
    if (strcmp(key, "background_input") == 0) { cfg->backgroundInput = ParseBool(value); return 1; }
    if (strcmp(key, "pause_unfocused") == 0) { cfg->pauseUnfocused = ParseBool(value); return 1; }
    if (strcmp(key, "fast_forward_toggle") == 0) { cfg->fastForwardToggle = ParseBool(value); return 1; }
#ifdef PORT_PC
    if (strcmp(key, "language") == 0) {
        if (value == NULL) return 0;
        cfg->language = strcmp(value, "es") == 0 ? PORT_LANGUAGE_SPANISH
                        : strcmp(value, "en") == 0 ? PORT_LANGUAGE_ENGLISH : PORT_LANGUAGE_AUTO;
        return 2;
    }
    if (strcmp(key, "state_slot") == 0) {
        int v;
        if (value == NULL) return 0;
        v = atoi(value);
        cfg->stateSlot = v < 1 ? 1 : v > PORT_STATE_SLOTS ? PORT_STATE_SLOTS : v;
        return 2;
    }
    if (strcmp(key, "autosave") == 0) { cfg->autosave = ParseBool(value); return 1; }
    if (strcmp(key, "autosave_max") == 0) {
        int v;
        if (value == NULL) return 0;
        v = atoi(value);
        cfg->autosaveMax = v < 1 ? 1 : v > PORT_AUTOSAVE_MAX ? PORT_AUTOSAVE_MAX : v;
        return 2;
    }
#endif
    if (strcmp(key, "xbox_buttons") == 0) {
        BOOL x = ParseBool(value);
        /* Switch the pad's face buttons to the layout's defaults. Explicit bindings (pad_a = ...)
         * survive because Port_SaveConfig writes them after this key. */
        if (x != cfg->xboxButtons) Port_DefaultFaceBindings(&cfg->bind, x);
        cfg->xboxButtons = x;
        return 1;
    }
    if ((strncmp(key, "key_", 4) == 0 || strncmp(key, "pad_", 4) == 0) && value != NULL) {
        int a;
        for (a = 0; a < PORT_ACT_COUNT; a++) {
            if (strcmp(key + 4, kActions[a].name) == 0) {
                ParseBind(key[0] == 'k' ? cfg->bind.key[a] : cfg->bind.pad[a], value);
                return 2;
            }
        }
    }
    return 0;
}

static char *Trim(char *s) {
    char *end;
    while (isspace((unsigned char)*s)) s++;
    end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1])) *--end = '\0';
    return s;
}

static void LoadConfigFile(PortConfig *cfg, const char *path, BOOL required) {
    char line[1024];
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        if (required) Port_Log("cannot read config %s\n", path);
        return;
    }
    while (fgets(line, sizeof(line), f) != NULL) {
        char *eq, *key, *s = Trim(line);
        if (*s == '\0' || *s == '#' || *s == ';' || *s == '[') continue;
        eq = strchr(s, '=');
        if (eq != NULL) *eq = '\0';
        key = Trim(s);
        if (!ApplySetting(cfg, key, eq != NULL ? Trim(eq + 1) : NULL)) {
            Port_Log("%s: unknown setting '%s'\n", path, key);
        }
    }
    fclose(f);
}

const char *Port_ConfigPath(void) { return sConfigPath; }
#ifdef PORT_PC
void Port_SetDefaultConfigPath(const char *path) { snprintf(sConfigPath, sizeof(sConfigPath), "%s", path); }
#endif

/* The settings as "key = value" lines, in the order Port_SaveConfig writes them. */
static int ConfigLines(const PortConfig *cfg, char lines[][160], int max) {
    int n = 0, a;
#define LINE(...) do { if (n < max) snprintf(lines[n++], 160, __VA_ARGS__); } while (0)
    if (cfg->rom[0] != '\0') LINE("rom = %s", cfg->rom);
    LINE("layout = %s", cfg->layout == COMPOSITOR_LAYOUT_SIDE_BY_SIDE ? "side" : Compositor_LayoutName(cfg->layout));
    LINE("main = %s", cfg->mainScreen == PORT_SCREEN_BOTTOM ? "bottom" : "top");
    LINE("inset = %d", cfg->overlayVisible ? 1 : 0);
#ifdef PORT_PC
    LINE("language = %s", cfg->language == PORT_LANGUAGE_SPANISH ? "es" : cfg->language == PORT_LANGUAGE_ENGLISH ? "en" : "auto");
    LINE("show_fps = %d", cfg->showFps ? 1 : 0);
#endif
    LINE("scale = %d", cfg->scale);
    LINE("fullscreen = %d", cfg->fullscreen ? 1 : 0);
    LINE("vsync = %d", cfg->vsync ? 1 : 0);
    LINE("integer_scale = %d", cfg->integerScale ? 1 : 0);
    LINE("linear = %d", cfg->linearFilter ? 1 : 0);
    if (cfg->tvScale == 0) LINE("resolution = auto");
    else LINE("resolution = %d", cfg->tvScale);
    LINE("downsample = %d", cfg->downsample);
    LINE("msaa = %d", cfg->msaa);
    LINE("fxaa = %d", cfg->fxaa ? 1 : 0);
    LINE("api = %s", cfg->api == 1 ? "vulkan" : cfg->api == 2 ? "direct3d" : "opengl");
    LINE("fsr = %d", cfg->fsr);
    LINE("fsr_version = %s", cfg->fsrVersion ? "1" : "auto");
    LINE("texture_filter = %d", cfg->textureFilter);
#ifdef PORT_PC
    LINE("ds_rounding = %d", cfg->dsRounding ? 1 : 0);
    LINE("guard_band = %d", cfg->guardBand ? 1 : 0);
    if (cfg->frameRate == PORT_FRAMERATE_DISPLAY) LINE("frame_rate = display");
    else LINE("frame_rate = %d", cfg->frameRate);
    LINE("aspect = %s", cfg->aspect == PORT_ASPECT_16_9 ? "16:9" : cfg->aspect == PORT_ASPECT_21_9 ? "21:9" : cfg->aspect == PORT_ASPECT_AUTO ? "auto" : "4:3");
    LINE("ui = %s", cfg->ui == PORT_UI_EXPANDED ? "expanded" : "standard");
#endif
    LINE("renderer = %s", cfg->renderer == PORT_RENDERER_SOFTWARE ? "software"
                          : cfg->api == 1 ? "vulkan" : cfg->api == 2 ? "direct3d" : "opengl");
    LINE("background_input = %d", cfg->backgroundInput ? 1 : 0);
    LINE("pause_unfocused = %d", cfg->pauseUnfocused ? 1 : 0);
    LINE("fast_forward_toggle = %d", cfg->fastForwardToggle ? 1 : 0);
#ifdef PORT_PC
    LINE("state_slot = %d", cfg->stateSlot);
    LINE("autosave = %d", cfg->autosave ? 1 : 0);
    LINE("autosave_max = %d", cfg->autosaveMax);
#endif
    LINE("volume = %d", cfg->volume);
    LINE("music_volume = %d", cfg->musicVolume);
    LINE("sfx_volume = %d", cfg->sfxVolume);
    LINE("xbox_buttons = %d", cfg->xboxButtons ? 1 : 0);
    for (a = 0; a < PORT_ACT_COUNT; a++) {
        const char (*k)[PORT_BIND_NAME] = cfg->bind.key[a], (*p)[PORT_BIND_NAME] = cfg->bind.pad[a];
        LINE("key_%s = %s%s%s", kActions[a].name, k[0][0] || !k[1][0] ? (k[0][0] ? k[0] : "none") : k[1],
             k[0][0] && k[1][0] ? ", " : "", k[0][0] && k[1][0] ? k[1] : "");
        LINE("pad_%s = %s%s%s", kActions[a].name, p[0][0] || !p[1][0] ? (p[0][0] ? p[0] : "none") : p[1],
             p[0][0] && p[1][0] ? ", " : "", p[0][0] && p[1][0] ? p[1] : "");
    }
#undef LINE
    return n;
}

static BOOL KeyIs(const char *line, const char *key) {
    size_t n = strlen(key);
    while (isspace((unsigned char)*line)) line++;
    if (strncmp(line, key, n) != 0) return FALSE;
    line += n;
    while (*line == ' ' || *line == '\t') line++;
    return *line == '=' || *line == '\0' || *line == '\r' || *line == '\n';
}

BOOL Port_SaveConfig(const PortConfig *cfg, const char *path) {
    static char lines[64 + PORT_ACT_COUNT * 2][160];
    static char old[256][1024];
    BOOL done[64 + PORT_ACT_COUNT * 2];
    char tmp[1100], line[1024];
    int n = ConfigLines(cfg, lines, (int)(sizeof(lines) / sizeof(lines[0]))), nOld = 0, i, k;
    FILE *f = fopen(path, "r");
    memset(done, 0, sizeof(done));
    if (f != NULL) {
        while (nOld < 256 && fgets(line, sizeof(line), f) != NULL) {
            size_t len = strlen(line);
            while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
            snprintf(old[nOld++], sizeof(old[0]), "%s", line);
        }
        fclose(f);
    }
    snprintf(tmp, sizeof(tmp), "%s.tmp", path);
    f = fopen(tmp, "w");
    if (f == NULL) {
        Port_Log("cannot write %s\n", tmp);
        return FALSE;
    }
    for (i = 0; i < nOld; i++) {
        BOOL replaced = FALSE;
        /* "hires" is an old name for "resolution". "frames" applies to one run and is not saved. */
        if (KeyIs(old[i], "hires") || KeyIs(old[i], "frames")) continue;
        for (k = 0; k < n; k++) {
            char key[64];
            const char *eq = strchr(lines[k], ' ');
            size_t kl = eq ? (size_t)(eq - lines[k]) : strlen(lines[k]);
            if (kl >= sizeof(key)) kl = sizeof(key) - 1;
            memcpy(key, lines[k], kl);
            key[kl] = '\0';
            if (KeyIs(old[i], key)) {
                if (!done[k]) fprintf(f, "%s\n", lines[k]);
                done[k] = TRUE;
                replaced = TRUE;
                break;
            }
        }
        if (!replaced) fprintf(f, "%s\n", old[i]);
    }
    for (k = 0; k < n; k++)
        if (!done[k]) fprintf(f, "%s\n", lines[k]);
    fclose(f);
    remove(path);
    if (rename(tmp, path) != 0) {
        Port_Log("cannot write %s\n", path);
        return FALSE;
    }
    return TRUE;
}

BOOL Port_ParseConfig(PortConfig *cfg, int argc, char **argv) {
    const char *configPath = NULL;
    const char *env;
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--help") == 0 || strcmp(argv[i], "-h") == 0) {
            Port_PrintUsage(argv[0]);
            return FALSE;
        }
        if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) configPath = argv[i + 1];
    }
    if (configPath != NULL) snprintf(sConfigPath, sizeof(sConfigPath), "%s", configPath);
    LoadConfigFile(cfg, sConfigPath, configPath != NULL);

    env = getenv("RH_DATA_DIR");
    if (env != NULL && env[0] != '\0') snprintf(cfg->dataRoot, sizeof(cfg->dataRoot), "%s", env);

    for (i = 1; i < argc; i++) {
        const char *a = argv[i];
        int used;
        if (strncmp(a, "--", 2) != 0) continue;
        if (strcmp(a, "--config") == 0) {
            i++;
            continue;
        }
        /* Command-line flags (--fullscreen etc.) take no value and switch the option on. */
        used = ApplySetting(cfg, a + 2, NULL);
        if (used == 0) used = ApplySetting(cfg, a + 2, i + 1 < argc ? argv[i + 1] : NULL);
        if (used == 2) i++;
    }
    return TRUE;
}

/* ---- Lifetime ---- */

static void ResolveDataRoot(char *root, size_t size) {
    char probe[PORT_PATH_MAX];
    size_t n;
    /* Accepts either the ROM root or its Data/ folder. */
    Port_JoinPath(probe, sizeof(probe), root, "Data/Data.bin");
    if (Port_FileExists(probe)) return;
    Port_JoinPath(probe, sizeof(probe), root, "Data.bin");
    if (Port_FileExists(probe)) {
        n = strlen(root);
        while (n > 0 && (root[n - 1] == '/' || root[n - 1] == '\\')) root[--n] = '\0';
        while (n > 0 && root[n - 1] != '/' && root[n - 1] != '\\') n--;
        if (n == 0) {
            snprintf(root, size, ".");
        } else {
            root[n - 1] = '\0';
        }
    }
}

BOOL Port_Init(const PortConfig *cfg) {
    PlatformConfig pc;
    char dataDir[PORT_PATH_MAX];
    int w, h;

    memset(&sPort, 0, sizeof(sPort));
    sPort.cfg = *cfg;
    if (sPort.cfg.frameNs == 0) sPort.cfg.frameNs = PORT_DS_FRAME_NS;

    Compositor_Init(&sPort.compositor);
    sPort.compositor.layout = cfg->layout;
    sPort.compositor.mainScreen = cfg->mainScreen;
    sPort.compositor.integerScale = cfg->integerScale;
    sPort.compositor.overlayVisible = cfg->overlayVisible;
    UpdateTvWidth();
    Compositor_PreferredSize(&sPort.compositor, cfg->scale, &w, &h);

    memset(&pc, 0, sizeof(pc));
    pc.title = "Radiant Historia";
    pc.windowW = w;
    pc.windowH = h;
    /* RH_WINDOW_SIZE=WxH: the window's size, for testing the "auto" aspect. */
    if (getenv("RH_WINDOW_SIZE") != NULL) sscanf(getenv("RH_WINDOW_SIZE"), "%dx%d", &pc.windowW, &pc.windowH);
    pc.fullscreen = cfg->fullscreen;
    pc.vsync = cfg->vsync;
    pc.linearFilter = cfg->linearFilter;
    if (!Platform_Init(&pc)) return FALSE;
#ifdef PORT_PC
    Platform_SetBindings(&sPort.cfg.bind, sPort.cfg.xboxButtons);
    Platform_SetInputOptions(sPort.cfg.backgroundInput, sPort.cfg.fastForwardToggle);
    Platform_SetVolume(sPort.cfg.volume);
#endif

    if (sPort.cfg.dataRoot[0] != '\0') {
        ResolveDataRoot(sPort.cfg.dataRoot, sizeof(sPort.cfg.dataRoot));
        NitroFs_SetRoot(sPort.cfg.dataRoot);
        Port_JoinPath(dataDir, sizeof(dataDir), sPort.cfg.dataRoot, "Data");
        if (!PortDataBin_Open(dataDir)) {
            Port_Log("Data.bin not mounted; check --data (got '%s')\n", sPort.cfg.dataRoot);
        }
    } else if (!sPort.cfg.noDataRoot) {
        Port_Log("no data root given (--data DIR, RH_DATA_DIR or %s)\n", CONFIG_FILE);
    }

    OS_Init();
    FS_Init(FS_DMA_NOT_USE);

    sPort.initialized = TRUE;
    sPort.running = TRUE;
    sPort.nextFrameNs = Platform_TicksNs() + sPort.cfg.frameNs;
    return TRUE;
}

void Port_Shutdown(void) {
    if (!sPort.initialized) return;
    PortDataBin_Close();
    Platform_Shutdown();
    sPort.initialized = FALSE;
    sPort.running = FALSE;
}

/* ---- Frame ---- */

u64 g_portPaceNs; /* total time waited for the next frame */

/* When the frame being made is due. */
u64 Port_FrameDueNs(void) { return sPort.nextFrameNs; }

#ifdef PORT_PC
/* How far the picture being drawn is between two game frames, 0 to 0.99, for interpolating the
 * 3D. `next` is the turn of the frame after the one last presented.
 *
 * With vsync, presents return at irregular times, so the display time is counted: one refresh
 * after the last picture, pulled a tenth of the way to the clock. Off by more than a refresh and
 * a half, it jumps to the clock. */
static double PresentFrac(u64 next) {
    u64 period = sPort.cfg.frameNs, now = Platform_TicksNs(), s0 = next + sPort.runNs;
    double t = (double)now, f;
    if (sPort.cfg.vsync) {
        double rate = Platform_GetRefreshRate(), step = rate > 1.0 ? 1e9 / rate : 0.0;
        double est = (double)now + step, d;
        t = sPort.shownNs + step;
        d = est - t;
        if (sPort.shownNs == 0.0 || step == 0.0 || d > step * 1.5 || d < -step * 1.5) t = est;
        else t += d * 0.1;
        sPort.shownNs = t;
    }
    /* the frame's own V-blank is at s0 - period */
    f = (t - (double)s0) / (double)period + 1.0;
    return f < 0.0 ? 0.0 : f > 0.99 ? 0.99 : f;
}

/* RH_PRESENTLOG: logs how evenly the 3D's time advances. Each picture shows the game at frame +
 * frac. Once a second this prints the shortest and longest step between two pictures, in ms of game
 * time. At a steady rate both equal the display's refresh period. */
static void PresentJitter(double frac, BOOL vblank) {
    static int log = -1, n;
    static u64 t0;
    static double c, last, lo, hi;
    u64 now;
    double at, d;
    if (log < 0) log = getenv("RH_PRESENTLOG") != NULL;
    if (!log) return;
    now = Platform_TicksNs();
    if (vblank) c += 1.0;
    at = (c + frac) * (double)sPort.cfg.frameNs / 1e6;
    d = at - last;
    last = at;
    if (!t0) {
        t0 = now;
        lo = 1e9;
        hi = 0;
        n = 0;
        return;
    }
    if (d < lo) lo = d;
    if (d > hi) hi = d;
    n++;
    if (now - t0 >= 1000000000ull) {
        Port_Log("motion: %d pictures, the 3D's time %.2f to %.2f ms on at each\n", n, lo, hi);
        t0 = 0;
    }
}
#endif

#ifdef PORT_PC
/* Waits until host time t: sleeps most of the way, because OS sleeps are coarse, then spins. */
static void WaitUntil(u64 t) {
    u64 now = Platform_TicksNs();
    if (now >= t) return;
    if (t - now > 2000000ull) Platform_SleepNs(t - now - 1500000ull);
    while (Platform_TicksNs() < t) {
    }
}

/* Time between two pictures when PortConfig.frameRate is above the game's rate, else 0. Pictures
 * between the game's frames are then drawn by the present hook and presented by PresentBetween. */
static u64 PresentStep(void) {
    double rate = sPort.cfg.frameRate == PORT_FRAMERATE_DISPLAY ? Platform_GetRefreshRate() : (double)sPort.cfg.frameRate;
    if (sPort.presentHook == NULL || sPort.cfg.frameRate == 0 || sPort.input.fastForward) return 0;
    if (sPort.cfg.vsync && rate > Platform_GetRefreshRate()) rate = Platform_GetRefreshRate();
    if (rate * (double)sPort.cfg.frameNs < 1.1e9) return 0; /* not above the game's frame rate */
    return (u64)(1e9 / rate);
}

/* Without vsync a clock at the requested rate spaces the pictures. Every picture waits for its
 * tick, including the V-blank's. */
static void WaitTick(u64 step) {
    u64 now = Platform_TicksNs();
    if (sPort.tickNs == 0 || now > sPort.tickNs + step) sPort.tickNs = now; /* behind: restart */
    WaitUntil(sPort.tickNs);
    sPort.tickNs += step;
}

static void PresentBetween(void) {
    u64 step = PresentStep();
    int i;
    if (step == 0) return;
    for (i = 1; i < 32; i++) {
        double frac;
        /* Start the next frame now only if its picture will be ready by the next refresh (or
         * tick, without vsync). Otherwise present one in between first, or the last one would be
         * shown twice. */
        u64 by = sPort.cfg.vsync || sPort.tickNs == 0 ? Platform_TicksNs() + step : sPort.tickNs;
        if (sPort.nextFrameNs + sPort.runNs + step / 8 <= by) break;
        if (!sPort.cfg.vsync) WaitTick(step);
        frac = PresentFrac(sPort.nextFrameNs);
        sPort.presentHook(frac);
        Platform_Present(sPort.fb[PORT_SCREEN_TOP], sPort.fb[PORT_SCREEN_BOTTOM], sPort.tv, sPort.tvW, sPort.tvH,
                         &sPort.frame);
        sPort.presentsBetween++;
        PresentJitter(frac, FALSE);
    }
}

void Port_SetPresentHook(PortPresentHook hook) { sPort.presentHook = hook; }
#endif

#ifndef PORT_PC
/* Dreamcast: starts each frame on a display refresh. The DS runs at 59.83 Hz and the display at
 * 59.94, so timing by the clock would stutter. The game runs 0.19% fast, and the sound follows
 * (sound_pull). Late frames catch up by at most four refreshes. FALSE if the display's refreshes
 * cannot be used. */
static BOOL PaceToRefresh(void) {
    static int off = -1; /* RH_PACE=clock: time frames by the clock only */
    u32 count, turn;
    u64 last, period, start;
    if (off < 0) off = getenv("RH_PACE") != NULL && strcmp(getenv("RH_PACE"), "clock") == 0;
    if (off) return FALSE;
    if (!Platform_DisplayClock(&count, &last, &period) || sPort.cfg.frameNs < 1000000ull) {
        sPort.onRefresh = FALSE;
        return FALSE;
    }
    if (!sPort.onRefresh) sPort.refreshTurn = count; /* switching from the clock */
    sPort.onRefresh = TRUE;
    turn = ++sPort.refreshTurn;
    start = Platform_TicksNs();
    if ((s32)(count - turn) < 0) {
        /* Sleep to 1.5 ms before the refresh, because the system's sleeps are coarse, then poll. */
        u64 at = last + (u64)(turn - count) * period;
        if (at > start + 2000000ull) Platform_SleepNs(at - start - 1500000ull);
        do {
            Platform_DisplayClock(&count, &last, &period);
        } while ((s32)(count - turn) < 0);
        g_portPaceNs += Platform_TicksNs() - start;
    } else if (count - turn > 4) {
        sPort.refreshTurn = turn = count - 4;
    }
    /* The frame is due at the refresh after its own. */
    sPort.nextFrameNs = last + period - (u64)(count - turn) * period;
    return TRUE;
}

/* The refresh at which the frame being presented began. Its picture is shown a fixed number of
 * refreshes later (dc_flip.c). */
BOOL Port_PictureTurn(u32 *turn) {
    *turn = sPort.pictureTurn;
    return sPort.pictureTimed;
}
#endif

static void Pace(void) {
    u64 now = Platform_TicksNs();
    u64 period = sPort.cfg.frameNs;

#ifdef PORT_PC
    PresentBetween();
    now = Platform_TicksNs();
#endif
    if (sPort.input.fastForward) {
        sPort.nextFrameNs = now + period;
#ifndef PORT_PC
        sPort.onRefresh = FALSE; /* start again from the refresh at which fast forward ends */
#endif
        return;
    }
#ifndef PORT_PC
    if (PaceToRefresh()) return;
#endif
    if (now < sPort.nextFrameNs) {
        u64 wait = sPort.nextFrameNs - now;
        /* Sleep most of the way, because OS sleeps are coarse, then spin. */
        if (wait > 2000000ull) Platform_SleepNs(wait - 1500000ull);
        while (Platform_TicksNs() < sPort.nextFrameNs) {
        }
        g_portPaceNs += wait;
        sPort.nextFrameNs += period;
    } else {
        /* Behind: no wait. Up to four frames of lateness are carried over, so that a game slightly
         * under full speed catches up on short frames instead of waiting. The limit covers long
         * stops such as a debugger or a dragged window. */
        sPort.nextFrameNs += period;
        if (now > sPort.nextFrameNs && now - sPort.nextFrameNs > period * 4) sPort.nextFrameNs = now - period * 4;
    }
}

void Port_SetPauseMenu(BOOL has) { sPort.pauseMenu = has; }

static void HandleHotkeys(u32 hotkeys) {
    Compositor *c = &sPort.compositor;
    if ((hotkeys & PORT_HOTKEY_MENU) && !sPort.pauseMenu) sPort.running = FALSE; /* Esc quits */
    if (hotkeys & PORT_HOTKEY_NEXT_LAYOUT) {
        Compositor_NextLayout(c);
        Port_ApplyLayout();
    }
    if (hotkeys & PORT_HOTKEY_TOGGLE_OVERLAY) Compositor_ToggleOverlay(c);
    if (hotkeys & PORT_HOTKEY_SWAP_SCREENS) Compositor_SwapScreens(c);
#ifdef PORT_PC
    /* cycles through auto (from the window), 1x, 2x and 3x */
    if (hotkeys & PORT_HOTKEY_TV_HIRES) {
        sPort.cfg.tvScale = sPort.cfg.tvScale == 0 ? 1 : sPort.cfg.tvScale >= 3 ? 0 : sPort.cfg.tvScale + 1;
        sPort.cfg.internalScale = sPort.cfg.tvScale; /* the hardware renderer follows */
    }
#else
    if (hotkeys & PORT_HOTKEY_TV_HIRES) sPort.cfg.tvScale = sPort.cfg.tvScale == 2 ? 1 : 2;
#endif
    if (hotkeys & PORT_HOTKEY_NEXT_LAYOUT) sPort.cfg.layout = c->layout;
    if (hotkeys & PORT_HOTKEY_TOGGLE_OVERLAY) sPort.cfg.overlayVisible = c->overlayVisible;
    if (hotkeys & PORT_HOTKEY_SWAP_SCREENS) sPort.cfg.mainScreen = c->mainScreen;
    if (hotkeys & PORT_HOTKEY_RENDERER) {
        Port_NextRenderer();
    }
    if (hotkeys & PORT_HOTKEY_FULLSCREEN) {
        Platform_SetFullscreen(!Platform_IsFullscreen());
        sPort.cfg.fullscreen = Platform_IsFullscreen();
    }
    if (hotkeys & (PORT_HOTKEY_SCREENSHOT | PORT_HOTKEY_SCREENSHOT_NATIVE)) {
#ifdef PORT_PC
        /* Use the first free number in the screenshot folder (Port_SetScreenshotDir). */
        char name[1100];
        FILE *f;
        do {
            snprintf(name, sizeof(name), "%s%sscreenshot_%03d.png", sShotDir, sShotDir[0] ? "/" : "",
                     sPort.screenshotCount++);
            f = fopen(name, "rb");
            if (f != NULL) fclose(f);
        } while (f != NULL && sPort.screenshotCount < 100000);
        if (hotkeys & PORT_HOTKEY_SCREENSHOT_NATIVE) Platform_RequestNativeScreenshot(name);
        else Platform_RequestScreenshot(name);
#else
        char name[64];
        snprintf(name, sizeof(name), "screenshot_%03d.bmp", sPort.screenshotCount++);
        Platform_RequestScreenshot(name);
#endif
        Port_Log("screenshot: %s\n", name);
    }
    if (hotkeys & (PORT_HOTKEY_NEXT_LAYOUT | PORT_HOTKEY_TOGGLE_OVERLAY | PORT_HOTKEY_SWAP_SCREENS |
                   PORT_HOTKEY_TV_HIRES)) {
        char title[128];
        snprintf(title, sizeof(title), "Radiant Historia [%s%s]", Compositor_LayoutName(c->layout),
                 c->layout == COMPOSITOR_LAYOUT_SINGLE
                     ? (c->mainScreen == PORT_SCREEN_TOP ? ", top" : ", bottom")
                 : "");
        if (c->layout == COMPOSITOR_LAYOUT_TV) {
            int s = Port_GetTvScale() / Port_GetTvDownsample();
            size_t n = strlen(title) - 1;
            snprintf(title + n, sizeof(title) - n, ", %dx%d%s]", TvContentW() * s, 240 * s,
                     Port_GetTvDownsample() > 1 ? " downsampled" : "");
        }
        Platform_SetTitle(title);
    }
}

static void UpdateTouch(void) {
    PortScreen s;
    int x, y;
    sPort.touch.down = FALSE;
    if (sPort.input.pointerDown &&
        Compositor_OutputToScreen(&sPort.frame, sPort.input.pointerX, sPort.input.pointerY, &s, &x, &y) &&
        s == PORT_SCREEN_BOTTOM) {
        sPort.touch.down = TRUE;
        sPort.touch.x = x;
        sPort.touch.y = y;
    }
}

#ifdef PORT_PC
static int FrameDownsample(void) {
    int d = Port_GetTvDownsample();
    return sPort.tvH > 240 && (sPort.tvH / 240) % d == 0 ? d : 1;
}
#endif

void Port_VBlank(void) {
    int w, h;
#ifdef PORT_PC
    double vfrac = 0.0;
#else
    BOOL paced;
#endif
    if (!sPort.initialized) return;

    Platform_GetOutputSize(&w, &h);
    UpdateTvWidth();
    Compositor_Layout(&sPort.compositor, w, h, &sPort.frame);
#ifdef PORT_PC
    /* From the frame itself (tvH is 240 times the scale it was rendered at), because the setting
     * may have changed since. */
    Platform_SetTvDownsample(FrameDownsample());
    {
        u64 now = Platform_TicksNs();
        if (sPort.paceEndNs && now > sPort.paceEndNs) {
            u64 run = now - sPort.paceEndNs;
            if (run > sPort.cfg.frameNs) run = sPort.cfg.frameNs;
            sPort.runNs = sPort.runNs ? (sPort.runNs * 7 + run) / 8 : run;
        }
        sPort.vblankPresentNs = now;
        {
            /* RH_PRESENTLOG: frames and presents a second, and the time to make a frame */
            static int log = -1;
            static u64 t0;
            static u32 frames;
            if (log < 0) log = getenv("RH_PRESENTLOG") != NULL;
            if (log) {
                frames++;
                if (!t0) t0 = now;
                if (now - t0 >= 1000000000ull) {
                    double s = (double)(now - t0) / 1e9;
                    Port_Log("frames %.1f/s, presents %.1f/s, a frame made in %.2f ms\n", frames / s,
                             (frames + sPort.presentsBetween) / s, sPort.runNs / 1e6);
                    frames = sPort.presentsBetween = 0;
                    t0 = now;
                }
            }
        }
    }
    if (PresentStep() != 0 && !sPort.cfg.vsync) WaitTick(PresentStep());
    vfrac = sPort.presentHook != NULL && sPort.cfg.frameRate != 0 && !sPort.input.fastForward
                ? PresentFrac(sPort.nextFrameNs)
                : 0.0;
    if (vfrac > 0.5) vfrac = 0.5;
    if (sPort.presentHook != NULL) sPort.presentHook(vfrac);
#else
    /* Dreamcast: the picture is normally presented as soon as the frame ends, which gives the
     * PowerVR the most time to draw it (dc_flip.c). Platform_BeforePace and the wait come after it.
     * If the PowerVR still has a picture waiting and no room for this one, they come first. */
    sPort.pictureTurn = sPort.refreshTurn;
    sPort.pictureTimed = sPort.onRefresh;
    paced = !Platform_PictureRoom();
    if (paced) {
        Platform_BeforePace();
        Pace();
    }
#endif
    Platform_Present(sPort.fb[PORT_SCREEN_TOP], sPort.fb[PORT_SCREEN_BOTTOM], sPort.tv, sPort.tvW, sPort.tvH,
                     &sPort.frame);
#ifdef PORT_PC
    PresentJitter(vfrac, TRUE);

    Pace();
#else
    if (!paced) {
        Platform_BeforePace();
        Pace();
    }
#endif
#ifdef PORT_PC
    sPort.paceEndNs = Platform_TicksNs();
#endif

    Platform_PollInput(&sPort.input);
#ifdef PORT_PC
    /* pause_unfocused: the game waits while the window is in the background. */
    if (sPort.cfg.pauseUnfocused && !Platform_HasFocus() && !sPort.input.quit) {
        while (!Platform_HasFocus() && !sPort.input.quit) {
            Platform_SleepNs(16000000ull);
            Platform_PollInput(&sPort.input);
            Port_Redraw();
        }
        sPort.nextFrameNs = Platform_TicksNs() + sPort.cfg.frameNs;
    }
#endif
    if (sPort.input.quit) sPort.running = FALSE;
    HandleHotkeys(sPort.input.hotkeys);
    Platform_GetOutputSize(&w, &h);
    UpdateTvWidth();
    Compositor_Layout(&sPort.compositor, w, h, &sPort.frame);
    UpdateTouch();

    sPort.frameCount++;
    if (sPort.cfg.maxFrames > 0 && sPort.frameCount >= (u64)sPort.cfg.maxFrames) sPort.running = FALSE;

    NitroOs_DispatchVBlank();
    if (sPort.hook != NULL) sPort.hook(sPort.hookUser);
}

void Port_ApplyLayout(void) {
    int w, h;
    UpdateTvWidth();
    if (!Platform_IsFullscreen()) {
        Compositor_PreferredSize(&sPort.compositor, sPort.cfg.scale, &w, &h);
        Platform_SetWindowSize(w, h);
    }
}

/* ---- Accessors ---- */

void Port_SetTvFrame(const u16 *pixels, int w, int h) {
    sPort.tv = pixels;
    sPort.tvW = w;
    sPort.tvH = h;
    sPort.compositor.tvScreen = pixels != NULL;
#ifdef PORT_PC
    sPort.compositor.tvFrameW = pixels != NULL && h > 0 ? w * 240 / h : 0; /* in tv pixels */
#endif
}

void Port_SetTvBlank(BOOL blank) {
    sPort.compositor.tvBlank = blank;
}

u16 *Port_GetFramebuffer(PortScreen screen) {
    return sPort.fb[screen == PORT_SCREEN_BOTTOM ? PORT_SCREEN_BOTTOM : PORT_SCREEN_TOP];
}

#ifdef PORT_PC
/* The scale shown on the display: the resolution setting, or with 0 the one nearest to the window's
 * size, from 1 to 3. */
static int TvShownScale(void) {
    int s = sPort.cfg.tvScale, max = sPort.tvScaleMax > 0 ? sPort.tvScaleMax : 2;
    if (s <= 0) {
        int w, h, cw = TvContentW();
        Platform_GetOutputSize(&w, &h);
        s = (w + cw / 2) / cw < (h + 120) / 240 ? (w + cw / 2) / cw : (h + 120) / 240;
        if (s > 3) s = 3; /* 4x (1280x960) is too slow for the software renderer */
    }
    if (s > max) s = max;
    return s < 1 ? 1 : s;
}

int Port_GetTvDownsample(void) {
    int s = TvShownScale(), max = sPort.tvScaleMax > 0 ? sPort.tvScaleMax : 2, d = sPort.cfg.downsample;
    while (d > 1 && s * d > max) d /= 2;
    return d < 1 ? 1 : d;
}

int Port_GetTvScale(void) {
    return TvShownScale() * Port_GetTvDownsample();
}
#else
int Port_GetTvDownsample(void) { return 1; }

int Port_GetTvScale(void) {
    return sPort.cfg.tvScale;
}
#endif

void Port_SetTvScaleMax(int max) { sPort.tvScaleMax = max; }

#ifdef PORT_PC
void Port_SetTvSideMax(int max) { sTvSideMax = max; }

int Port_GetTvSide(void) {
    int w = 0, h = 0, side;
    if (sPort.cfg.aspect == PORT_ASPECT_16_9 || (sPort.cfg.aspect == PORT_ASPECT_AUTO && !sPort.initialized)) {
        side = 53; /* 426x240, the nearest to 16:9 (auto before Port_Init: the first window is 16:9) */
    } else if (sPort.cfg.aspect == PORT_ASPECT_21_9) {
        side = 124; /* 568x240, the nearest to 64:27, which is sold as 21:9 */
    } else if (sPort.cfg.aspect == PORT_ASPECT_AUTO) {
        Platform_GetOutputSize(&w, &h);
        /* 240 lines at the window's shape, rounded to a whole pixel on each side */
        side = w > 0 && h > 0 ? (int)(((long long)w * 240 * 2 / h - 640 + 2) / 4) : 0;
    } else {
        side = 0;
    }
    if (side > sTvSideMax) side = sTvSideMax;
    return side < 0 ? 0 : side;
}
#endif

const PortConfig *Port_GetConfig(void) { return &sPort.cfg; }

void Port_ApplyConfig(const PortConfig *cfg) {
    Compositor *c = &sPort.compositor;
    BOOL relayout = cfg->layout != c->layout || cfg->scale != sPort.cfg.scale;
#ifdef PORT_PC
    relayout = relayout || cfg->aspect != sPort.cfg.aspect; /* the window takes the new shape */
#endif
    u64 frameNs = sPort.cfg.frameNs;
    long maxFrames = sPort.cfg.maxFrames;
    sPort.cfg = *cfg;
    sPort.cfg.frameNs = frameNs; /* these two belong to the run, not the settings */
    sPort.cfg.maxFrames = maxFrames;
    c->layout = cfg->layout;
    c->mainScreen = cfg->mainScreen;
    c->integerScale = cfg->integerScale;
    c->overlayVisible = cfg->overlayVisible;
    if (relayout) Port_ApplyLayout();
    if (cfg->fullscreen != Platform_IsFullscreen()) Platform_SetFullscreen(cfg->fullscreen);
#ifdef PORT_PC
    Platform_SetBindings(&cfg->bind, cfg->xboxButtons);
    Platform_SetInputOptions(cfg->backgroundInput, cfg->fastForwardToggle);
    Platform_SetVolume(cfg->volume);
    Platform_SetVsync(cfg->vsync);
    Platform_SetLinearFilter(cfg->linearFilter);
#endif
}

void Port_Redraw(void) {
    int w, h;
    if (!sPort.initialized) return;
    Platform_GetOutputSize(&w, &h);
    UpdateTvWidth();
    Compositor_Layout(&sPort.compositor, w, h, &sPort.frame);
#ifdef PORT_PC
    Platform_SetTvDownsample(FrameDownsample());
#endif
    Platform_Present(sPort.fb[PORT_SCREEN_TOP], sPort.fb[PORT_SCREEN_BOTTOM], sPort.tv, sPort.tvW, sPort.tvH,
                     &sPort.frame);
}

void Port_SetRenderer(int renderer) {
    sPort.cfg.renderer = renderer == PORT_RENDERER_HARDWARE ? PORT_RENDERER_HARDWARE : PORT_RENDERER_SOFTWARE;
}

/* Cycles through software and each hardware renderer in the build. */
void Port_NextRenderer(void) {
    static const char *const kName[3] = { "OpenGL", "Vulkan", "Direct3D" };
    int api = sPort.cfg.api;
    if (sPort.cfg.renderer != PORT_RENDERER_HARDWARE) {
        sPort.cfg.renderer = PORT_RENDERER_HARDWARE;
        sPort.cfg.api = 0;
    } else {
        api++;
#ifndef RH_VULKAN
        if (api == 1) api++;
#endif
#ifndef RH_D3D
        if (api == 2) api++;
#endif
        if (api > 2) sPort.cfg.renderer = PORT_RENDERER_SOFTWARE;
        else sPort.cfg.api = api;
    }
    Port_Log("renderer: %s\n", sPort.cfg.renderer == PORT_RENDERER_HARDWARE ? kName[sPort.cfg.api] : "software");
}

int Port_GetRenderer(void) {
    return sPort.cfg.renderer;
}

void Port_SetTextureFilter(int mode) {
    sPort.cfg.textureFilter = mode;
}

int Port_GetTextureFilter(void) {
    return sPort.cfg.textureFilter;
}

void Port_SetInternalScale(int scale) {
    sPort.cfg.internalScale = scale < 0 ? 0 : scale > 8 ? 8 : scale;
}

int Port_GetInternalScale(void) {
    return sPort.cfg.internalScale;
}

BOOL Port_IsRunning(void) {
    return sPort.running;
}

void Port_RequestQuit(void) {
    sPort.running = FALSE;
}

u64 Port_GetFrameCount(void) {
    return sPort.frameCount;
}

Compositor *Port_GetCompositor(void) {
    return &sPort.compositor;
}

BOOL gPortXYByLabel;

const PortHostInput *Port_GetHostInput(void) {
    return &sPort.input;
}

const PortTouch *Port_GetTouch(void) {
    return &sPort.touch;
}

const char *Port_GetDataRoot(void) {
    return sPort.cfg.dataRoot;
}

void Port_SetVBlankHook(PortVBlankHook hook, void *user) {
    sPort.hook = hook;
    sPort.hookUser = user;
}
