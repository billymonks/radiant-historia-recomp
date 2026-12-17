/*
 * PC backend: SDL2 window, input, timing and three ways to present:
 *   - SDL's renderer draws the framebuffers (the default)
 *   - OpenGL 3.3 (Platform_UseGl) draws what gl_gpu.c's compose hook returns
 *   - Vulkan or Direct3D 11 (Platform_UseVk, RH_VULKAN), the same with vk_gpu.c
 */
#define SDL_MAIN_HANDLED
#include <SDL.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gl_api.h"
#include "port/log.h"
#include "port/platform.h"
#include "port/port.h"
#include <math.h>

#include "png_write.h"
#include "sdl_platform.h"
#ifdef RH_VULKAN
#include "vk_core.h"
#include "vk_spv.h"
#endif
#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

#define MAX_PADS 4
#define NSCREENS (PORT_SCREEN_COUNT + 1)

static struct {
    SDL_Window *window;
    int winW, winH; /* size when not full screen */
    SDL_Renderer *renderer;
    SDL_Texture *tex[NSCREENS]; /* top, bottom, tv screen */
    int tvW, tvH;               /* size of the tv screen texture */
    SDL_GameController *pads[MAX_PADS];
    BOOL fullscreen;
    BOOL vsync;
    BOOL linear;      /* bilinear filtering of the screens (--linear) */
    BOOL scaleDirty;  /* linear changed: apply it to the textures in the next game frame */
    int tvDown;       /* Platform_SetTvDownsample */
    int glDown;       /* Platform_SetGlDownsample: composed screens are this many times larger */
    SDL_Texture *tvSmall; /* the downsampled tv screen, ARGB8888 */
    int smallW, smallH;
    u32 *smallPixels;
    int volume;       /* 0 to 100 */
    char screenshotPath[1024];
    char uiShotPath[1024]; /* PlatformSdl_RequestUiScreenshot: includes the menus */
    char thumbPath[1024];  /* PlatformSdl_RequestThumbnail: the screens only, small */
    char nativePath[1024]; /* Platform_RequestNativeScreenshot */
    u64 perfFreq;
    /* OpenGL presenter (Platform_UseGl) */
    SDL_GLContext gl;
    GLuint glProg, glVao, glWhite;
    GLuint glTex[NSCREENS]; /* framebuffers uploaded when there is no compose hook */
    int glTexW[NSCREENS], glTexH[NSCREENS];
    GLint uRect, uTint, uFlip;
    PlatformGlComposeFn compose;
    int vk;           /* the presenter of Platform_UseVk: 1 Vulkan, 2 Direct3D 11 */
    PlatformVkComposeFn vkCompose;
    void *vkComposeUser;
    void *composeUser;
} sSdl;

static BOOL CreateSdlRenderer(void);
static void DestroySdlRenderer(void);
static void VkPresenterFree(void);

/* ---- Lifetime ---- */

/* Raises the process priority, so that the game keeps its frame rate when other programs use every
 * core, and turns off Windows' power throttling, which it may apply to a covered window.
 * RH_PRIORITY=normal|above|high (default high). */
static void RaisePriority(void) {
#ifdef _WIN32
    const char *e = getenv("RH_PRIORITY");
    DWORD level = HIGH_PRIORITY_CLASS;
    if (e != NULL && strcmp(e, "normal") == 0) return;
    if (e != NULL && strcmp(e, "above") == 0) level = ABOVE_NORMAL_PRIORITY_CLASS;
    SetPriorityClass(GetCurrentProcess(), level);
#ifdef PROCESS_POWER_THROTTLING_CURRENT_VERSION
    {
        PROCESS_POWER_THROTTLING_STATE st;
        memset(&st, 0, sizeof st);
        st.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
        st.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED; /* StateMask 0: never */
        SetProcessInformation(GetCurrentProcess(), ProcessPowerThrottling, &st, sizeof st);
    }
#endif
#endif
}

BOOL Platform_Init(const PlatformConfig *cfg) {
    Uint32 flags = SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_OPENGL;

    SDL_SetMainReady();
    RaisePriority();
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_GAMECONTROLLER | SDL_INIT_TIMER | SDL_INIT_AUDIO) != 0) {
        Port_Log("SDL_Init: %s\n", SDL_GetError());
        return FALSE;
    }
    sSdl.perfFreq = SDL_GetPerformanceFrequency();

    if (cfg->fullscreen) flags |= SDL_WINDOW_FULLSCREEN_DESKTOP;
    /* RH_WINDOW_HIDDEN=1: never show the window, so that tests do not take the focus or the
     * keyboard. */
    if (getenv("RH_WINDOW_HIDDEN") != NULL) flags |= SDL_WINDOW_HIDDEN;
    sSdl.fullscreen = cfg->fullscreen;
    sSdl.winW = cfg->windowW;
    sSdl.winH = cfg->windowH;
    sSdl.window = SDL_CreateWindow(cfg->title, SDL_WINDOWPOS_CENTERED, SDL_WINDOWPOS_CENTERED,
                                   cfg->windowW, cfg->windowH, flags);
    if (sSdl.window == NULL) {
        Port_Log("SDL_CreateWindow: %s\n", SDL_GetError());
        return FALSE;
    }

    sSdl.vsync = cfg->vsync;
    sSdl.linear = cfg->linearFilter;
    sSdl.tvDown = 1;
    sSdl.glDown = 1;
    sSdl.volume = 100;
    if (!CreateSdlRenderer()) return FALSE;

    SDL_GameControllerEventState(SDL_ENABLE);
    return TRUE;
}

static BOOL CreateSdlRenderer(void) {
    int i;
    SDL_GL_ResetAttributes();
    SDL_SetHint(SDL_HINT_RENDER_DRIVER, "opengl");
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, sSdl.linear ? "1" : "0");
    sSdl.renderer = SDL_CreateRenderer(sSdl.window, -1,
                                       SDL_RENDERER_ACCELERATED |
                                           (sSdl.vsync ? SDL_RENDERER_PRESENTVSYNC : 0));
    if (sSdl.renderer == NULL) {
        Port_Log("SDL_CreateRenderer: %s\n", SDL_GetError());
        return FALSE;
    }

    for (i = 0; i <= PORT_SCREEN_COUNT; i++) {
        /* SDL's BGR555 has red in the low bits, like the DS. */
        sSdl.tex[i] = SDL_CreateTexture(sSdl.renderer, SDL_PIXELFORMAT_BGR555, SDL_TEXTUREACCESS_STREAMING,
                                        i == PORT_SCREEN_TV ? 320 : PORT_SCREEN_W,
                                        i == PORT_SCREEN_TV ? 240 : PORT_SCREEN_H);
        if (sSdl.tex[i] == NULL) {
            Port_Log("SDL_CreateTexture: %s\n", SDL_GetError());
            return FALSE;
        }
        SDL_SetTextureBlendMode(sSdl.tex[i], SDL_BLENDMODE_BLEND);
    }
    sSdl.tvW = 320;
    sSdl.tvH = 240;
    return TRUE;
}

static void DestroySdlRenderer(void) {
    int i;
    for (i = 0; i <= PORT_SCREEN_COUNT; i++) {
        if (sSdl.tex[i] != NULL) SDL_DestroyTexture(sSdl.tex[i]);
        sSdl.tex[i] = NULL;
    }
    if (sSdl.tvSmall != NULL) SDL_DestroyTexture(sSdl.tvSmall);
    sSdl.tvSmall = NULL;
    sSdl.smallW = sSdl.smallH = 0;
    if (sSdl.renderer != NULL) SDL_DestroyRenderer(sSdl.renderer);
    sSdl.renderer = NULL;
}

/* Called before a presenter is destroyed, to free the menus' resources. */
static PlatformSdlResetHook sUiReset;

void PlatformSdl_SetUiResetHook(PlatformSdlResetHook hook) {
    sUiReset = hook;
}

static PlatformSdlWindowHook sWindowHook;

void PlatformSdl_SetWindowHook(PlatformSdlWindowHook hook) {
    sWindowHook = hook;
}

/* Recreates the window in the same place, for a switch between OpenGL, Vulkan and Direct3D. A
 * window keeps the pixel format OpenGL gave it, and a swapchain made on it later can stall and
 * show nothing until the window is refocused. Nothing may be drawing in the window. */
static void RemakeWindow(BOOL gl) {
    Uint32 flags = SDL_GetWindowFlags(sSdl.window);
    Uint32 keep = flags & (SDL_WINDOW_RESIZABLE | SDL_WINDOW_ALLOW_HIGHDPI | SDL_WINDOW_HIDDEN | SDL_WINDOW_MAXIMIZED);
    char title[256];
    int x, y, w, h;
    SDL_Window *win;
    snprintf(title, sizeof title, "%s", SDL_GetWindowTitle(sSdl.window));
    SDL_GetWindowPosition(sSdl.window, &x, &y);
    SDL_GetWindowSize(sSdl.window, &w, &h);
    if (sSdl.fullscreen) {
        /* On the same display, with the windowed size for when full screen is left. */
        int d = SDL_GetWindowDisplayIndex(sSdl.window);
        x = y = d >= 0 ? (int)SDL_WINDOWPOS_CENTERED_DISPLAY(d) : (int)SDL_WINDOWPOS_CENTERED;
        w = sSdl.winW;
        h = sSdl.winH;
        keep = (keep & ~(Uint32)SDL_WINDOW_MAXIMIZED) | SDL_WINDOW_FULLSCREEN_DESKTOP;
    }
    win = SDL_CreateWindow(title, x, y, w, h, keep | (gl ? SDL_WINDOW_OPENGL : 0));
    if (win == NULL) {
        Port_Log("SDL_CreateWindow: %s\n", SDL_GetError());
        return; /* keep the old one */
    }
    SDL_DestroyWindow(sSdl.window);
    sSdl.window = win;
    if (!(keep & SDL_WINDOW_HIDDEN)) SDL_RaiseWindow(win);
    if (sWindowHook != NULL) sWindowHook(win);
}

/* ---- OpenGL presenter ---- */

static const char kPresentVs[] =
    "uniform vec4 uRect;  /* x, y, w, h in clip space */\n"
    "uniform int uFlip;   /* the texture's row 0 is the picture's bottom */\n"
    "out vec2 vUv;\n"
    "void main() {\n"
    "    vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
    "    vUv = vec2(c.x, uFlip != 0 ? c.y : 1.0 - c.y);\n"
    "    gl_Position = vec4(uRect.xy + c * uRect.zw, 0.0, 1.0);\n"
    "}\n";
static const char kPresentFs[] =
    "uniform sampler2D uTex;\n"
    "uniform vec4 uTint;\n"
    "in vec2 vUv;\n"
    "out vec4 oColor;\n"
    "void main() { oColor = vec4(texture(uTex, vUv).rgb, 1.0) * uTint; }\n";

static void DestroyGl(void) {
    int i;
    if (sSdl.gl == NULL) return;
    SDL_GL_MakeCurrent(sSdl.window, sSdl.gl);
    if (sSdl.glProg) glDeleteProgram(sSdl.glProg);
    if (sSdl.glVao) glDeleteVertexArrays(1, &sSdl.glVao);
    if (sSdl.glWhite) glDeleteTextures(1, &sSdl.glWhite);
    for (i = 0; i < NSCREENS; i++) {
        if (sSdl.glTex[i]) glDeleteTextures(1, &sSdl.glTex[i]);
        sSdl.glTex[i] = 0;
        sSdl.glTexW[i] = sSdl.glTexH[i] = 0;
    }
    sSdl.glProg = sSdl.glVao = sSdl.glWhite = 0;
    SDL_GL_MakeCurrent(sSdl.window, NULL);
    SDL_GL_DeleteContext(sSdl.gl);
    sSdl.gl = NULL;
}

static BOOL CreateGl(void) {
    static const u32 white = 0xFFFFFFFF;
    int major = 0, minor = 0;
    SDL_GL_ResetAttributes();
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, 3);
    SDL_GL_SetAttribute(SDL_GL_CONTEXT_PROFILE_MASK, SDL_GL_CONTEXT_PROFILE_CORE);
    SDL_GL_SetAttribute(SDL_GL_DOUBLEBUFFER, 1);
    SDL_GL_SetAttribute(SDL_GL_DEPTH_SIZE, 0);
    SDL_GL_SetAttribute(SDL_GL_STENCIL_SIZE, 0);
    sSdl.gl = SDL_GL_CreateContext(sSdl.window);
    if (sSdl.gl == NULL) {
        Port_Log("OpenGL 3.3: %s\n", SDL_GetError());
        return FALSE;
    }
    SDL_GL_MakeCurrent(sSdl.window, sSdl.gl);
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_MAJOR_VERSION, &major);
    SDL_GL_GetAttribute(SDL_GL_CONTEXT_MINOR_VERSION, &minor);
    if (major * 10 + minor < 33 || !GlApi_Load()) {
        Port_Log("OpenGL 3.3 core not available (got %d.%d)\n", major, minor);
        DestroyGl();
        return FALSE;
    }
    SDL_GL_SetSwapInterval(sSdl.vsync ? 1 : 0);
    sSdl.glProg = GlApi_Program("present", kPresentVs, kPresentFs, NULL);
    if (!sSdl.glProg) {
        DestroyGl();
        return FALSE;
    }
    sSdl.uRect = glGetUniformLocation(sSdl.glProg, "uRect");
    sSdl.uTint = glGetUniformLocation(sSdl.glProg, "uTint");
    sSdl.uFlip = glGetUniformLocation(sSdl.glProg, "uFlip");
    glGenVertexArrays(1, &sSdl.glVao);
    glGenTextures(1, &sSdl.glWhite);
    glBindTexture(GL_TEXTURE_2D, sSdl.glWhite);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, &white);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    Port_Log("OpenGL: %s, %s\n", (const char *)glGetString(GL_RENDERER), (const char *)glGetString(GL_VERSION));
    return TRUE;
}

BOOL Platform_UseGl(BOOL on) {
    if (on && sSdl.vk) Platform_UseVk(0);
    if (sSdl.vk) return FALSE;
    if (on == (sSdl.gl != NULL)) return on;
    if (sUiReset != NULL) sUiReset();
    if (on) {
        DestroySdlRenderer();
        if (CreateGl()) return TRUE;
        CreateSdlRenderer();
        return FALSE;
    }
    DestroyGl();
    CreateSdlRenderer();
    return FALSE;
}

BOOL Platform_GlActive(void) {
    return sSdl.gl != NULL;
}

void Platform_SetGlCompose(PlatformGlComposeFn fn, void *user) {
    sSdl.compose = fn;
    sSdl.composeUser = user;
}

void Platform_Shutdown(void) {
    int i;
    for (i = 0; i < MAX_PADS; i++) {
        if (sSdl.pads[i] != NULL) SDL_GameControllerClose(sSdl.pads[i]);
    }
    if (sUiReset != NULL) sUiReset();
    VkPresenterFree();
    DestroyGl();
    DestroySdlRenderer();
    free(sSdl.smallPixels);
    if (sSdl.window != NULL) SDL_DestroyWindow(sSdl.window);
    SDL_Quit();
    memset(&sSdl, 0, sizeof(sSdl));
}

/* ---- Window ---- */

void Platform_GetOutputSize(int *w, int *h) {
    if (sSdl.vk) {
        SDL_GetWindowSizeInPixels(sSdl.window, w, h);
        return;
    }
    if (sSdl.gl != NULL) {
        SDL_GL_GetDrawableSize(sSdl.window, w, h);
        return;
    }
    if (SDL_GetRendererOutputSize(sSdl.renderer, w, h) != 0) {
        *w = 0;
        *h = 0;
    }
}

void Platform_SetWindowSize(int w, int h) {
    sSdl.winW = w;
    sSdl.winH = h;
    if (!sSdl.fullscreen) SDL_SetWindowSize(sSdl.window, w, h);
}

void Platform_SetFullscreen(BOOL fullscreen) {
    if (SDL_SetWindowFullscreen(sSdl.window, fullscreen ? SDL_WINDOW_FULLSCREEN_DESKTOP : 0) == 0) {
        sSdl.fullscreen = fullscreen;
    }
}

BOOL Platform_IsFullscreen(void) {
    return sSdl.fullscreen;
}

void Platform_SetTitle(const char *title) {
    SDL_SetWindowTitle(sSdl.window, title);
}

/* ---- Input ---- */

static void AddPad(int deviceIndex) {
    int i;
    for (i = 0; i < MAX_PADS; i++) {
        if (sSdl.pads[i] == NULL) {
            sSdl.pads[i] = SDL_GameControllerOpen(deviceIndex);
            return;
        }
    }
}

static void RemovePad(SDL_JoystickID id) {
    int i;
    for (i = 0; i < MAX_PADS; i++) {
        if (sSdl.pads[i] != NULL &&
            SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(sSdl.pads[i])) == id) {
            SDL_GameControllerClose(sSdl.pads[i]);
            sSdl.pads[i] = NULL;
        }
    }
}

/* Bindings (key_* and pad_* in rh_port.ini): two keys and two pad inputs an action. A pad input
 * is a button, "lefttrigger", "righttrigger" or two together ("back+start"). The left stick also
 * works as the D-pad, and gives the field analog movement. */
#define PAD_TRIGGER_L SDL_CONTROLLER_BUTTON_MAX
#define PAD_TRIGGER_R (SDL_CONTROLLER_BUTTON_MAX + 1)
#define PAD_DEAD 16000

typedef struct PadBind {
    int n;     /* inputs in the chord, 0 = unbound */
    int in[2]; /* SDL_GameControllerButton, or PAD_TRIGGER_* */
} PadBind;

static struct {
    SDL_Scancode key[PORT_ACT_COUNT][PORT_BIND_SLOTS];
    PadBind pad[PORT_ACT_COUNT][PORT_BIND_SLOTS];
    BOOL xbox, background, ffToggle, ffOn;
    u32 padHotHeld; /* pad hotkey actions held last frame, one bit each */
    u32 latch;      /* inputs of a chord that acted: hidden from the game until released */
    PlatformSdlEventHook eventHook;
    PlatformSdlDrawHook drawHook;
} sIn;

int PlatformSdl_PadInputFromName(const char *name) {
    SDL_GameControllerButton b;
    if (strcmp(name, "lefttrigger") == 0) return PAD_TRIGGER_L;
    if (strcmp(name, "righttrigger") == 0) return PAD_TRIGGER_R;
    b = SDL_GameControllerGetButtonFromString(name);
    return b == SDL_CONTROLLER_BUTTON_INVALID ? -1 : (int)b;
}

const char *PlatformSdl_PadInputName(int in) {
    if (in == PAD_TRIGGER_L) return "lefttrigger";
    if (in == PAD_TRIGGER_R) return "righttrigger";
    return SDL_GameControllerGetStringForButton((SDL_GameControllerButton)in);
}

static PadBind ParsePad(const char *name) {
    PadBind p;
    char part[PORT_BIND_NAME];
    const char *plus = strchr(name, '+');
    memset(&p, 0, sizeof(p));
    if (name[0] == '\0') return p;
    if (plus != NULL) {
        size_t n = (size_t)(plus - name) < sizeof(part) - 1 ? (size_t)(plus - name) : sizeof(part) - 1;
        memcpy(part, name, n);
        part[n] = '\0';
        p.in[0] = PlatformSdl_PadInputFromName(part);
        p.in[1] = PlatformSdl_PadInputFromName(plus + 1);
        p.n = p.in[0] >= 0 && p.in[1] >= 0 ? 2 : 0;
    } else {
        p.in[0] = PlatformSdl_PadInputFromName(name);
        p.n = p.in[0] >= 0 ? 1 : 0;
    }
    if (p.n == 0) Port_Log("unknown pad button '%s'\n", name);
    return p;
}

void Platform_SetBindings(const PortBindings *b, BOOL xbox) {
    int a, k;
    for (a = 0; a < PORT_ACT_COUNT; a++) {
        for (k = 0; k < PORT_BIND_SLOTS; k++) {
            sIn.key[a][k] = b->key[a][k][0] ? SDL_GetScancodeFromName(b->key[a][k]) : SDL_SCANCODE_UNKNOWN;
            if (b->key[a][k][0] && sIn.key[a][k] == SDL_SCANCODE_UNKNOWN)
                Port_Log("unknown key '%s'\n", b->key[a][k]);
            sIn.pad[a][k] = ParsePad(b->pad[a][k]);
        }
    }
    sIn.xbox = xbox;
}

void Platform_SetInputOptions(BOOL background, BOOL ffToggle) {
    sIn.background = background;
    if (!ffToggle) sIn.ffOn = FALSE;
    sIn.ffToggle = ffToggle;
    /* SDL watches this hint: it keeps sending pad events while the window is in the background. */
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, background ? "1" : "0");
}

BOOL Platform_HasFocus(void) {
    return sSdl.window != NULL && (SDL_GetWindowFlags(sSdl.window) & SDL_WINDOW_INPUT_FOCUS) != 0;
}

void PlatformSdl_SetUiHooks(PlatformSdlEventHook eventHook, PlatformSdlDrawHook drawHook) {
    sIn.eventHook = eventHook;
    sIn.drawHook = drawHook;
}

SDL_Window *PlatformSdl_Window(void) { return sSdl.window; }
SDL_Renderer *PlatformSdl_Renderer(void) { return sSdl.renderer; }

static BOOL PadInputHeld(SDL_GameController *p, int in) {
    if (in == PAD_TRIGGER_L) return SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > PAD_DEAD;
    if (in == PAD_TRIGGER_R) return SDL_GameControllerGetAxis(p, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > PAD_DEAD;
    return SDL_GameControllerGetButton(p, (SDL_GameControllerButton)in) != 0;
}

/* The inputs held on one pad (bit n: input n). */
static u32 PadHeldMask(SDL_GameController *p) {
    u32 m = 0;
    int in;
    for (in = 0; in < SDL_CONTROLLER_BUTTON_MAX + 2; in++)
        if (PadInputHeld(p, in)) m |= 1u << in;
    return m;
}

static BOOL BindHeld(const PadBind *b, u32 held) {
    int k;
    if (b->n == 0) return FALSE;
    for (k = 0; k < b->n; k++)
        if (!(held & (1u << b->in[k]))) return FALSE;
    return TRUE;
}

static u32 BindMask(const PadBind *b) {
    u32 m = 0;
    int k;
    for (k = 0; k < b->n; k++) m |= 1u << b->in[k];
    return m;
}

/* The game's keys from one pad's inputs, without those of a chord that acted. */
static u16 PadKeys(u32 held) {
    u16 keys = 0;
    int a, k;
    held &= ~sIn.latch;
    for (a = 0; a < PORT_ACT_FIRST_HOTKEY; a++) {
        for (k = 0; k < PORT_BIND_SLOTS; k++) {
            if (BindHeld(&sIn.pad[a][k], held)) keys |= (u16)Port_ActionBit((PortAction)a);
        }
    }
    /* Xbox layout in battle: the pad's X and Y act by label (gPortXYByLabel), so the game's X and Y
     * are swapped from how they are bound elsewhere. */
    if (sIn.xbox && gPortXYByLabel && (keys & (PORT_KEY_X | PORT_KEY_Y)) != 0 &&
        (keys & (PORT_KEY_X | PORT_KEY_Y)) != (PORT_KEY_X | PORT_KEY_Y))
        keys ^= PORT_KEY_X | PORT_KEY_Y;
    return keys;
}

static u16 ReadKeyboard(void) {
    const Uint8 *ks = SDL_GetKeyboardState(NULL);
    u16 keys = 0;
    BOOL alt = (SDL_GetModState() & KMOD_ALT) != 0;
    int a, k;
    for (a = 0; a < PORT_ACT_FIRST_HOTKEY; a++) {
        for (k = 0; k < PORT_BIND_SLOTS; k++) {
            SDL_Scancode sc = sIn.key[a][k];
            if (sc == SDL_SCANCODE_UNKNOWN || !ks[sc]) continue;
            if (alt && sc == SDL_SCANCODE_RETURN) continue; /* Alt+Enter: fullscreen */
            keys |= (u16)Port_ActionBit((PortAction)a);
        }
    }
    return keys;
}

/* The hotkey for a key press. Also toggles fast forward in toggle mode. */
static u32 KeyHotkey(const SDL_KeyboardEvent *k) {
    u32 hot = 0;
    int a, s;
    if (k->keysym.scancode == SDL_SCANCODE_RETURN && (k->keysym.mod & KMOD_ALT)) return PORT_HOTKEY_FULLSCREEN;
    for (a = PORT_ACT_FIRST_HOTKEY; a < PORT_ACT_COUNT; a++) {
        for (s = 0; s < PORT_BIND_SLOTS; s++) {
            if (sIn.key[a][s] != k->keysym.scancode) continue;
            if (a == PORT_ACT_FAST_FORWARD) {
                if (sIn.ffToggle) sIn.ffOn = !sIn.ffOn;
            } else {
                hot |= Port_ActionBit((PortAction)a);
            }
        }
    }
    return hot;
}

void Platform_PollInput(PortHostInput *in) {
    SDL_Event e;
    int i, a, s, mx, my, winW, winH, outW, outH;
    Uint32 buttons;
    BOOL focus, padOn, ffHeld = FALSE;
    u32 padHot = 0, allHeld = 0;
    const Uint8 *ks;

    in->hotkeys = 0;
    while (SDL_PollEvent(&e)) {
        /* Handle pad changes and window close even if a menu takes the events. */
        if (e.type == SDL_CONTROLLERDEVICEADDED) AddPad(e.cdevice.which);
        if (e.type == SDL_CONTROLLERDEVICEREMOVED) RemovePad(e.cdevice.which);
        if (e.type == SDL_QUIT) in->quit = TRUE;
        if (sIn.eventHook != NULL && sIn.eventHook(&e)) continue; /* taken by a menu */
        switch (e.type) {
        case SDL_KEYDOWN:
            if (e.key.repeat) break;
            in->hotkeys |= KeyHotkey(&e.key);
            break;
        default:
            break;
        }
    }

    focus = Platform_HasFocus();
    padOn = focus || sIn.background;
    ks = SDL_GetKeyboardState(NULL);
    in->keys = focus ? ReadKeyboard() : 0;
    in->stickX = in->stickY = 0;
    for (i = 0; i < MAX_PADS; i++) {
        u32 held;
        if (sSdl.pads[i] == NULL || !padOn) continue;
        held = PadHeldMask(sSdl.pads[i]);
        allHeld |= held;
        /* pad hotkeys: chords on one pad */
        for (a = PORT_ACT_FIRST_HOTKEY; a < PORT_ACT_COUNT; a++) {
            for (s = 0; s < PORT_BIND_SLOTS; s++) {
                if (!BindHeld(&sIn.pad[a][s], held)) continue;
                padHot |= 1u << (a - PORT_ACT_FIRST_HOTKEY);
                if (sIn.pad[a][s].n > 1 && !(sIn.padHotHeld & (1u << (a - PORT_ACT_FIRST_HOTKEY))))
                    sIn.latch |= BindMask(&sIn.pad[a][s]);
            }
        }
        {
            /* The left stick as -128..127 for the field's analog movement (port/tv/system.c), from
             * the pad whose stick is pushed furthest. Past the dead zone it also acts as the D-pad. */
            Sint16 lx = SDL_GameControllerGetAxis(sSdl.pads[i], SDL_CONTROLLER_AXIS_LEFTX);
            Sint16 ly = SDL_GameControllerGetAxis(sSdl.pads[i], SDL_CONTROLLER_AXIS_LEFTY);
            int sx = lx / 256, sy = ly / 256;
            in->keys |= PadKeys(held);
            if (lx < -PAD_DEAD) in->keys |= PORT_KEY_LEFT;
            if (lx > PAD_DEAD) in->keys |= PORT_KEY_RIGHT;
            if (ly < -PAD_DEAD) in->keys |= PORT_KEY_UP;
            if (ly > PAD_DEAD) in->keys |= PORT_KEY_DOWN;
            if (sx * sx + sy * sy > in->stickX * in->stickX + in->stickY * in->stickY) {
                in->stickX = sx;
                in->stickY = sy;
            }
        }
    }
    sIn.latch &= allHeld; /* a chord's buttons go back to the game once released */
    for (a = PORT_ACT_FIRST_HOTKEY; a < PORT_ACT_COUNT; a++) {
        u32 bit = 1u << (a - PORT_ACT_FIRST_HOTKEY);
        if (!(padHot & bit) || (sIn.padHotHeld & bit)) continue; /* pressed this frame */
        if (a == PORT_ACT_FAST_FORWARD) {
            if (sIn.ffToggle) sIn.ffOn = !sIn.ffOn;
        } else {
            in->hotkeys |= Port_ActionBit((PortAction)a);
        }
    }
    sIn.padHotHeld = padHot;

    if (focus) {
        for (s = 0; s < PORT_BIND_SLOTS; s++) {
            SDL_Scancode sc = sIn.key[PORT_ACT_FAST_FORWARD][s];
            if (sc != SDL_SCANCODE_UNKNOWN && ks[sc]) ffHeld = TRUE;
        }
    }
    if (padHot & (1u << (PORT_ACT_FAST_FORWARD - PORT_ACT_FIRST_HOTKEY))) ffHeld = TRUE;
    in->fastForward = sIn.ffToggle ? sIn.ffOn : ffHeld;
    in->lidClosed = FALSE;

    /* The mouse is the stylus. Window points are converted to output pixels for high DPI. */
    buttons = SDL_GetMouseState(&mx, &my);
    SDL_GetWindowSize(sSdl.window, &winW, &winH);
    Platform_GetOutputSize(&outW, &outH);
    in->pointerDown = (buttons & SDL_BUTTON_LMASK) != 0 &&
                      (SDL_GetWindowFlags(sSdl.window) & SDL_WINDOW_MOUSE_FOCUS) != 0;
    in->pointerX = winW > 0 ? mx * outW / winW : mx;
    in->pointerY = winH > 0 ? my * outH / winH : my;
}

/* ---- Video ---- */

static PlatformSdlPictureHook sPictureHook;

void PlatformSdl_SetPictureHook(PlatformSdlPictureHook hook) {
    sPictureHook = hook;
}

/* Saves a picture (3 bytes a pixel, blue first, rows top down) as a PNG if the name ends in .png,
 * else as a BMP, then calls the picture hook. */
static void SavePicture(const char *path, const u8 *bgr, int pitch, int w, int h, BOOL thumb) {
    size_t n = strlen(path);
    BOOL ok;
    if (n >= 4 && SDL_strcasecmp(path + n - 4, ".png") == 0) {
        ok = Png_Write(path, bgr, pitch, w, h, TRUE);
        if (!ok) Port_Log("%s: not written\n", path);
    } else {
        SDL_Surface *o = SDL_CreateRGBSurfaceWithFormatFrom((void *)bgr, w, h, 24, pitch, SDL_PIXELFORMAT_BGR24);
        ok = o != NULL && SDL_SaveBMP(o, path) == 0;
        if (!ok) Port_Log("%s: %s\n", path, SDL_GetError());
        if (o != NULL) SDL_FreeSurface(o);
    }
    if (ok && sPictureHook != NULL) sPictureHook(path, thumb, bgr, pitch, w, h);
}

static void SaveScreenshot(int w, int h) {
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 24, SDL_PIXELFORMAT_BGR24);
    if (s == NULL) return;
    if (SDL_RenderReadPixels(sSdl.renderer, NULL, SDL_PIXELFORMAT_BGR24, s->pixels, s->pitch) == 0)
        SavePicture(sSdl.screenshotPath, (const u8 *)s->pixels, s->pitch, w, h, FALSE);
    SDL_FreeSurface(s);
}

/* The part of the output that the views cover, without the bars around them. */
static SDL_Rect ThumbRect(const CompositorFrame *frame, int outW, int outH) {
    SDL_Rect r = {0, 0, outW, outH};
    int i, x0 = outW, y0 = outH, x1 = 0, y1 = 0;
    for (i = 0; i < frame->count; i++) {
        const CompositorRect *d = &frame->views[i].dst;
        if (d->w <= 0 || d->h <= 0) continue;
        if (d->x < x0) x0 = d->x;
        if (d->y < y0) y0 = d->y;
        if (d->x + d->w > x1) x1 = d->x + d->w;
        if (d->y + d->h > y1) y1 = d->y + d->h;
    }
    if (x0 < 0) x0 = 0;
    if (y0 < 0) y0 = 0;
    if (x1 > outW) x1 = outW;
    if (y1 > outH) y1 = outH;
    if (x1 > x0 && y1 > y0) {
        r.x = x0;
        r.y = y0;
        r.w = x1 - x0;
        r.h = y1 - y0;
    }
    return r;
}

/* Saves a w x h picture (BGR, rows top down, pitch bytes apart) scaled down to fit 320x240. Each
 * output pixel is the average of the block it covers. */
#define THUMB_W 320
#define THUMB_H 240
static void SaveThumb(const u8 *px, int pitch, int w, int h, const char *path) {
    int tw = w, th = h, x, y;
    SDL_Surface *o;
    if (w <= 0 || h <= 0) return;
    if (tw > THUMB_W) th = (int)((s64)th * THUMB_W / tw), tw = THUMB_W;
    if (th > THUMB_H) tw = (int)((s64)tw * THUMB_H / th), th = THUMB_H;
    if (tw < 1) tw = 1;
    if (th < 1) th = 1;
    o = SDL_CreateRGBSurfaceWithFormat(0, tw, th, 24, SDL_PIXELFORMAT_BGR24);
    if (o == NULL) return;
    for (y = 0; y < th; y++) {
        int sy0 = (int)((s64)y * h / th), sy1 = (int)((s64)(y + 1) * h / th);
        u8 *out = (u8 *)o->pixels + y * o->pitch;
        if (sy1 <= sy0) sy1 = sy0 + 1;
        for (x = 0; x < tw; x++) {
            int sx0 = (int)((s64)x * w / tw), sx1 = (int)((s64)(x + 1) * w / tw), sx, sy;
            u32 sum[3] = {0, 0, 0}, n = 0;
            if (sx1 <= sx0) sx1 = sx0 + 1;
            for (sy = sy0; sy < sy1; sy++) {
                const u8 *p = px + (size_t)sy * (size_t)pitch + (size_t)sx0 * 3;
                for (sx = sx0; sx < sx1; sx++, p += 3) {
                    sum[0] += p[0];
                    sum[1] += p[1];
                    sum[2] += p[2];
                    n++;
                }
            }
            out[x * 3 + 0] = (u8)((sum[0] + n / 2) / n);
            out[x * 3 + 1] = (u8)((sum[1] + n / 2) / n);
            out[x * 3 + 2] = (u8)((sum[2] + n / 2) / n);
        }
    }
    SavePicture(path, (const u8 *)o->pixels, o->pitch, tw, th, TRUE);
    SDL_FreeSurface(o);
}

/* ---- Screenshot at the screens' own resolution (Platform_RequestNativeScreenshot) ---- */

/* A screen as drawn: 3 bytes a pixel, blue first, rows top down */
typedef struct ShotScreen {
    u8 *bgr;
    int w, h;
} ShotScreen;

static void ShotFrom555(ShotScreen *s, const u16 *px, int w, int h) {
    int i, n = w * h;
    s->bgr = (u8 *)malloc((size_t)n * 3);
    if (s->bgr == NULL) return;
    s->w = w;
    s->h = h;
    for (i = 0; i < n; i++) {
        u32 c = px[i];
        s->bgr[i * 3 + 2] = (u8)((c & 31) * 255 / 31);
        s->bgr[i * 3 + 1] = (u8)(((c >> 5) & 31) * 255 / 31);
        s->bgr[i * 3 + 0] = (u8)(((c >> 10) & 31) * 255 / 31);
    }
}

/* px: 4 bytes a pixel, red first, or blue first with bgra. flip: the rows are bottom up. */
static void ShotFromRgba(ShotScreen *s, const u8 *px, int w, int h, BOOL flip, BOOL bgra) {
    int x, y;
    s->bgr = (u8 *)malloc((size_t)w * (size_t)h * 3);
    if (s->bgr == NULL) return;
    s->w = w;
    s->h = h;
    for (y = 0; y < h; y++) {
        const u8 *p = px + (size_t)(flip ? h - 1 - y : y) * (size_t)w * 4;
        u8 *o = s->bgr + (size_t)y * (size_t)w * 3;
        for (x = 0; x < w; x++, p += 4, o += 3) {
            o[0] = bgra ? p[0] : p[2];
            o[1] = p[1];
            o[2] = bgra ? p[2] : p[0];
        }
    }
}

/* Downsampling: averages each f x f block, like the presenter. */
static void ShotBox(ShotScreen *s, int f) {
    int w, h, x, y, i, j, c;
    u8 *o;
    if (f < 2 || s->bgr == NULL || s->w % f != 0 || s->h % f != 0) return;
    w = s->w / f;
    h = s->h / f;
    o = (u8 *)malloc((size_t)w * (size_t)h * 3);
    if (o == NULL) return;
    for (y = 0; y < h; y++)
        for (x = 0; x < w; x++)
            for (c = 0; c < 3; c++) {
                u32 sum = 0;
                for (j = 0; j < f; j++)
                    for (i = 0; i < f; i++) sum += s->bgr[((size_t)(y * f + j) * (size_t)s->w + (size_t)(x * f + i)) * 3 + (size_t)c];
                o[((size_t)y * (size_t)w + (size_t)x) * 3 + (size_t)c] = (u8)((sum + (u32)(f * f) / 2) / (u32)(f * f));
            }
    free(s->bgr);
    s->bgr = o;
    s->w = w;
    s->h = h;
}

/* The software renderer's screens. */
static void ShotScreens555(ShotScreen *scr, const u16 *top, const u16 *bottom, const u16 *tv, int tvW, int tvH) {
    ShotFrom555(&scr[PORT_SCREEN_TOP], top, PORT_SCREEN_W, PORT_SCREEN_H);
    ShotFrom555(&scr[PORT_SCREEN_BOTTOM], bottom, PORT_SCREEN_W, PORT_SCREEN_H);
    if (tv != NULL) {
        ShotFrom555(&scr[PORT_SCREEN_TV], tv, tvW, tvH);
        ShotBox(&scr[PORT_SCREEN_TV], sSdl.tvDown);
    }
}

static void ShotFill(u8 *out, int ow, int oh, int x, int y, int w, int h, u8 v) {
    int i, j;
    for (j = y; j < y + h; j++) {
        if (j < 0 || j >= oh) continue;
        for (i = x; i < x + w; i++)
            if (i >= 0 && i < ow) memset(out + ((size_t)j * (size_t)ow + (size_t)i) * 3, v, 3);
    }
}

/* Saves the frame's views at the scale where the largest view shows its screen pixel for pixel.
 * That view is copied and the others (an inset) are scaled to match. The bars around the views are
 * left out. outW x outH is the output size the views were laid out for. Frees the screens. */
static void NativeShot(const CompositorFrame *frame, int outW, int outH, ShotScreen *scr, const char *path) {
    SDL_Rect b = ThumbRect(frame, outW, outH);
    int i, mainV = -1, ow = 0, oh = 0, edge;
    s64 best = 0;
    double k;
    u8 *out = NULL;
    SDL_Rect r[PORT_SCREEN_COUNT];
    for (i = 0; i < frame->count && i < PORT_SCREEN_COUNT; i++) {
        const CompositorView *v = &frame->views[i];
        s64 area = (s64)v->dst.w * v->dst.h;
        if (scr[v->screen].bgr == NULL || v->dst.w <= 0 || v->dst.h <= 0) continue;
        if (area > best) best = area, mainV = i;
    }
    if (mainV < 0) goto done;
    k = (double)scr[frame->views[mainV].screen].w / (double)frame->views[mainV].dst.w;
    edge = (int)(k + 0.5) < 1 ? 1 : (int)(k + 0.5);
    for (i = 0; i < frame->count && i < PORT_SCREEN_COUNT; i++) {
        const CompositorView *v = &frame->views[i];
        const ShotScreen *s = &scr[v->screen];
        memset(&r[i], 0, sizeof r[i]);
        if (s->bgr == NULL || v->dst.w <= 0 || v->dst.h <= 0) continue;
        r[i].x = (int)floor((double)(v->dst.x - b.x) * k + 0.5);
        r[i].y = (int)floor((double)(v->dst.y - b.y) * k + 0.5);
        r[i].w = i == mainV ? s->w : (int)((double)v->dst.w * k + 0.5);
        r[i].h = i == mainV ? s->h : (int)((double)v->dst.h * k + 0.5);
        if (r[i].w < 1) r[i].w = 1;
        if (r[i].h < 1) r[i].h = 1;
        if (r[i].x + r[i].w > ow) ow = r[i].x + r[i].w;
        if (r[i].y + r[i].h > oh) oh = r[i].y + r[i].h;
    }
    if (ow < 1 || oh < 1 || ow > 16384 || oh > 16384) goto done;
    out = (u8 *)calloc((size_t)ow * (size_t)oh, 3);
    if (out == NULL) goto done;
    for (i = 0; i < frame->count && i < PORT_SCREEN_COUNT; i++) {
        const CompositorView *v = &frame->views[i];
        const ShotScreen *s = &scr[v->screen];
        BOOL same;
        int x, y, c, a = v->alpha;
        if (r[i].w == 0) continue;
        same = r[i].w == s->w && r[i].h == s->h;
        for (y = 0; y < r[i].h; y++) {
            int oy = r[i].y + y, y0 = y, y1 = y, fy = 0;
            if (oy < 0 || oy >= oh) continue;
            if (!same) {
                double sy = ((double)y + 0.5) * s->h / r[i].h - 0.5;
                if (sy < 0) sy = 0;
                y0 = (int)sy;
                y1 = y0 + 1 < s->h ? y0 + 1 : y0;
                fy = (int)((sy - y0) * 256.0);
            }
            for (x = 0; x < r[i].w; x++) {
                int ox = r[i].x + x, px[3];
                u8 *o;
                if (ox < 0 || ox >= ow) continue;
                if (same) {
                    const u8 *p = s->bgr + ((size_t)y * (size_t)s->w + (size_t)x) * 3;
                    px[0] = p[0], px[1] = p[1], px[2] = p[2];
                } else {
                    double sx = ((double)x + 0.5) * s->w / r[i].w - 0.5;
                    int x0, x1, fx;
                    const u8 *p00, *p01, *p10, *p11;
                    if (sx < 0) sx = 0;
                    x0 = (int)sx;
                    x1 = x0 + 1 < s->w ? x0 + 1 : x0;
                    fx = (int)((sx - x0) * 256.0);
                    p00 = s->bgr + ((size_t)y0 * (size_t)s->w + (size_t)x0) * 3;
                    p01 = s->bgr + ((size_t)y0 * (size_t)s->w + (size_t)x1) * 3;
                    p10 = s->bgr + ((size_t)y1 * (size_t)s->w + (size_t)x0) * 3;
                    p11 = s->bgr + ((size_t)y1 * (size_t)s->w + (size_t)x1) * 3;
                    for (c = 0; c < 3; c++) {
                        int t0 = p00[c] * (256 - fx) + p01[c] * fx, t1 = p10[c] * (256 - fx) + p11[c] * fx;
                        px[c] = (t0 * (256 - fy) + t1 * fy + 32768) >> 16;
                    }
                }
                o = out + ((size_t)oy * (size_t)ow + (size_t)ox) * 3;
                for (c = 0; c < 3; c++) o[c] = (u8)((px[c] * a + o[c] * (255 - a) + 127) / 255);
            }
        }
        if (v->border) {
            ShotFill(out, ow, oh, r[i].x - edge, r[i].y - edge, r[i].w + 2 * edge, edge, 200);
            ShotFill(out, ow, oh, r[i].x - edge, r[i].y + r[i].h, r[i].w + 2 * edge, edge, 200);
            ShotFill(out, ow, oh, r[i].x - edge, r[i].y, edge, r[i].h, 200);
            ShotFill(out, ow, oh, r[i].x + r[i].w, r[i].y, edge, r[i].h, 200);
        }
    }
    SavePicture(path, out, ow * 3, ow, oh, FALSE);
done:
    free(out);
    for (i = 0; i < NSCREENS; i++) free(scr[i].bgr);
}

#ifndef GL_TEXTURE_WIDTH
#define GL_TEXTURE_WIDTH 0x1000
#define GL_TEXTURE_HEIGHT 0x1001
#endif

/* Reads a screen the hardware renderer drew into a texture (rows bottom up) and downsamples it. */
static void GlShotScreen(ShotScreen *s, GLuint tex) {
    GLint w = 0, h = 0;
    u8 *px;
    if (tex == 0) return;
    glBindTexture(GL_TEXTURE_2D, tex);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_WIDTH, &w);
    glGetTexLevelParameteriv(GL_TEXTURE_2D, 0, GL_TEXTURE_HEIGHT, &h);
    if (w <= 0 || h <= 0) return;
    px = (u8 *)malloc((size_t)w * (size_t)h * 4);
    if (px == NULL) return;
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glGetTexImage(GL_TEXTURE_2D, 0, GL_RGBA, GL_UNSIGNED_BYTE, px);
    ShotFromRgba(s, px, w, h, TRUE, FALSE);
    free(px);
    ShotBox(s, sSdl.glDown >= 4 ? 4 : sSdl.glDown > 1 ? 2 : 1);
}

static void SdlThumbnail(const CompositorFrame *frame, int outW, int outH) {
    SDL_Rect r = ThumbRect(frame, outW, outH);
    int pitch = r.w * 3;
    u8 *px = (u8 *)malloc((size_t)pitch * (size_t)r.h);
    if (px != NULL && SDL_RenderReadPixels(sSdl.renderer, &r, SDL_PIXELFORMAT_BGR24, px, pitch) == 0)
        SaveThumb(px, pitch, r.w, r.h, sSdl.thumbPath);
    free(px);
}

static void GlThumbnail(const CompositorFrame *frame, int outW, int outH) {
    SDL_Rect r = ThumbRect(frame, outW, outH);
    int pitch = r.w * 3, y;
    u8 *px = (u8 *)malloc((size_t)pitch * (size_t)r.h), *row = (u8 *)malloc((size_t)pitch);
    if (px != NULL && row != NULL) {
        glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
        glReadBuffer(GL_BACK);
        glPixelStorei(GL_PACK_ALIGNMENT, 1);
        glReadPixels(r.x, outH - r.y - r.h, r.w, r.h, GL_BGR, GL_UNSIGNED_BYTE, px);
        glPixelStorei(GL_PACK_ALIGNMENT, 4);
        for (y = 0; y < r.h / 2; y++) { /* GL's rows are bottom up */
            u8 *a = px + (size_t)y * (size_t)pitch, *b = px + (size_t)(r.h - 1 - y) * (size_t)pitch;
            memcpy(row, a, (size_t)pitch);
            memcpy(a, b, (size_t)pitch);
            memcpy(b, row, (size_t)pitch);
        }
        SaveThumb(px, pitch, r.w, r.h, sSdl.thumbPath);
    }
    free(px);
    free(row);
}

/* Uploads a screen's framebuffer to the presenter's texture, when there is no compose hook. */
static void GlUpload(int i, const u16 *px, int w, int h) {
    if (sSdl.glTex[i] == 0) glGenTextures(1, &sSdl.glTex[i]);
    glBindTexture(GL_TEXTURE_2D, sSdl.glTex[i]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    if (sSdl.glTexW[i] != w || sSdl.glTexH[i] != h) {
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGB5_A1, w, h, 0, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, px);
        sSdl.glTexW[i] = w;
        sSdl.glTexH[i] = h;
    } else {
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_SHORT_1_5_5_5_REV, px);
    }
}

static void GlQuad(int outW, int outH, int x, int y, int w, int h) {
    glUniform4f(sSdl.uRect, (float)x * 2.0f / (float)outW - 1.0f, 1.0f - (float)(y + h) * 2.0f / (float)outH,
                (float)w * 2.0f / (float)outW, (float)h * 2.0f / (float)outH);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
}

static void GlScreenshot(int w, int h, const char *path) {
    SDL_Surface *s = SDL_CreateRGBSurfaceWithFormat(0, w, h, 32, SDL_PIXELFORMAT_ABGR8888);
    SDL_Surface *o;
    int y;
    if (s == NULL) return;
    glBindFramebuffer(GL_READ_FRAMEBUFFER, 0);
    glReadBuffer(GL_BACK);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, s->pixels);
    o = SDL_ConvertSurfaceFormat(s, SDL_PIXELFORMAT_BGR24, 0);
    if (o != NULL) {
        /* GL's rows are bottom up */
        u8 *tmp = (u8 *)SDL_malloc((size_t)o->pitch);
        for (y = 0; y < h / 2 && tmp; y++) {
            u8 *a = (u8 *)o->pixels + y * o->pitch, *b = (u8 *)o->pixels + (h - 1 - y) * o->pitch;
            memcpy(tmp, a, (size_t)o->pitch);
            memcpy(a, b, (size_t)o->pitch);
            memcpy(b, tmp, (size_t)o->pitch);
        }
        SDL_free(tmp);
        SavePicture(path, (const u8 *)o->pixels, o->pitch, w, h, FALSE);
        SDL_FreeSurface(o);
    }
    SDL_FreeSurface(s);
}

static void UiShot(void);
static void VkShot(const char *path, const SDL_Rect *thumb);

/* Shows the finished picture. */
static void SwapNow(void) {
#ifdef RH_VULKAN
    if (sSdl.vk) {
        Vk_FrameEnd();
        return;
    }
#endif
    SDL_GL_SwapWindow(sSdl.window);
}

/* SwapNow, timed if RH_PRESENTLOG is set. Once a second this logs the median and longest time
 * between two pictures, how long the swap of the longest took, and how many pictures were late
 * (more than 1.5 times the median). */
static void GlSwap(void) {
    static int log = -1;
    static u64 last, t0;
    static double iv[512];
    static int n;
    u64 a, b;
    if (log < 0) log = getenv("RH_PRESENTLOG") != NULL;
    if (!log) {
        SwapNow();
        return;
    }
    a = SDL_GetPerformanceCounter();
    SwapNow();
    b = SDL_GetPerformanceCounter();
    {
        static double swapAtMax, maxIv;
        double f = (double)SDL_GetPerformanceFrequency();
        if (last) {
            double d = (double)(b - last) * 1000.0 / f;
            if (n < 512) iv[n++] = d;
            if (d > maxIv) {
                maxIv = d;
                swapAtMax = (double)(b - a) * 1000.0 / f;
            }
        }
        last = b;
        if (!t0) t0 = b;
        if ((double)(b - t0) / f >= 1.0 && n > 0) {
            double sorted[512], med;
            int i, j, late = 0;
            memcpy(sorted, iv, sizeof(double) * (size_t)n);
            for (i = 1; i < n; i++) {
                double v = sorted[i];
                for (j = i; j > 0 && sorted[j - 1] > v; j--) sorted[j] = sorted[j - 1];
                sorted[j] = v;
            }
            med = sorted[n / 2];
            for (i = 0; i < n; i++) late += iv[i] > med * 1.5;
            fprintf(stderr, "pictures: %d, %.2f ms apart (median), longest %.2f ms (its swap %.2f), %d late\n", n, med,
                    maxIv, swapAtMax, late);
            n = 0;
            maxIv = 0;
            t0 = b;
        }
    }
}

static void GlPresent(const u16 *top, const u16 *bottom, const u16 *tv, int tvW, int tvH, const CompositorFrame *frame) {
    PlatformGlScreens scr;
    int outW = 0, outH = 0, i;
    memset(&scr, 0, sizeof scr);
    SDL_GL_GetDrawableSize(sSdl.window, &outW, &outH);
    if (sSdl.compose != NULL) {
        sSdl.compose(sSdl.composeUser, &scr);
    } else {
        GlUpload(PORT_SCREEN_TOP, top, PORT_SCREEN_W, PORT_SCREEN_H);
        GlUpload(PORT_SCREEN_BOTTOM, bottom, PORT_SCREEN_W, PORT_SCREEN_H);
        if (tv != NULL) GlUpload(PORT_SCREEN_TV, tv, tvW, tvH);
        for (i = 0; i < NSCREENS; i++) scr.tex[i] = sSdl.glTex[i];
        if (tv == NULL) scr.tex[PORT_SCREEN_TV] = 0;
    }
    if (sSdl.nativePath[0] != '\0') {
        ShotScreen shot[NSCREENS];
        memset(shot, 0, sizeof shot);
        if (sSdl.compose != NULL) {
            for (i = 0; i < NSCREENS; i++) GlShotScreen(&shot[i], scr.tex[i]);
        } else {
            ShotScreens555(shot, top, bottom, tv, tvW, tvH);
        }
        NativeShot(frame, outW, outH, shot, sSdl.nativePath);
        sSdl.nativePath[0] = '\0';
    }
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glViewport(0, 0, outW, outH);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
    glClear(GL_COLOR_BUFFER_BIT);
    glUseProgram(sSdl.glProg);
    glBindVertexArray(sSdl.glVao);
    glActiveTexture(GL_TEXTURE0);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ZERO);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_FUNC_ADD);
    glUniform1i(sSdl.uFlip, sSdl.compose != NULL);
    for (i = 0; i < frame->count; i++) {
        const CompositorView *v = &frame->views[i];
        GLuint t = scr.tex[v->screen];
        if (t == 0) continue;
        int level = 0;
        glBindTexture(GL_TEXTURE_2D, t);
        if (sSdl.glDown > 1 && sSdl.compose != NULL) {
            /* Downsampling: the screen was drawn at glDown times its resolution. Mipmap level 1
             * (2x) or 2 (4x) is the picture box-filtered back to that resolution. */
            level = sSdl.glDown >= 4 ? 2 : 1;
            glGenerateMipmap(GL_TEXTURE_2D);
        }
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, level);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, sSdl.linear ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, sSdl.linear ? GL_LINEAR : GL_NEAREST);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        glUniform4f(sSdl.uTint, 1.0f, 1.0f, 1.0f, (float)v->alpha / 255.0f);
        GlQuad(outW, outH, v->dst.x, v->dst.y, v->dst.w, v->dst.h);
        if (level) glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_BASE_LEVEL, 0); /* as rendering needs */
        if (v->border) {
            const CompositorRect *d = &v->dst;
            glBindTexture(GL_TEXTURE_2D, sSdl.glWhite);
            glUniform4f(sSdl.uTint, 200.0f / 255.0f, 200.0f / 255.0f, 200.0f / 255.0f, 1.0f);
            GlQuad(outW, outH, d->x - 1, d->y - 1, d->w + 2, 1);
            GlQuad(outW, outH, d->x - 1, d->y + d->h, d->w + 2, 1);
            GlQuad(outW, outH, d->x - 1, d->y, 1, d->h);
            GlQuad(outW, outH, d->x + d->w, d->y, 1, d->h);
        }
    }
    glDisable(GL_BLEND);
    glBindVertexArray(0);
    glUseProgram(0);
    if (sSdl.screenshotPath[0] != '\0') {
        GlScreenshot(outW, outH, sSdl.screenshotPath);
        sSdl.screenshotPath[0] = '\0';
    }
    if (sSdl.thumbPath[0] != '\0') {
        GlThumbnail(frame, outW, outH);
        sSdl.thumbPath[0] = '\0';
    }
    if (sIn.drawHook != NULL) sIn.drawHook(); /* menus, not in screenshots */
    UiShot();
    GlSwap();
}

/* Saves PlatformSdl_RequestUiScreenshot's picture, with the menus drawn. */
static void UiShot(void) {
    if (sSdl.uiShotPath[0] != '\0') {
        char keep[1024];
        int w, h;
        Platform_GetOutputSize(&w, &h);
        if (sSdl.vk) {
            VkShot(sSdl.uiShotPath, NULL);
        } else if (sSdl.gl != NULL) {
            GlScreenshot(w, h, sSdl.uiShotPath);
        } else {
            memcpy(keep, sSdl.screenshotPath, sizeof(keep));
            memcpy(sSdl.screenshotPath, sSdl.uiShotPath, sizeof(keep));
            SaveScreenshot(w, h);
            memcpy(sSdl.screenshotPath, keep, sizeof(keep));
        }
        sSdl.uiShotPath[0] = '\0';
    }
}

/* ---- Vulkan presenter ---- */

#ifdef RH_VULKAN
static struct {
    VkPipe pipe;
    VkImg tex[NSCREENS]; /* framebuffers uploaded when there is no compose hook */
    VkImg white;
} sVkP;

static void VkPresenterFree(void) {
    int i;
    if (!sSdl.vk) return;
    Vk_Flush(TRUE);
    for (i = 0; i < NSCREENS; i++) Vk_ImgFree(&sVkP.tex[i]);
    Vk_ImgFree(&sVkP.white);
    Vk_PipeFree(&sVkP.pipe);
    Vk_Shutdown();
    memset(&sVkP, 0, sizeof sVkP);
    sSdl.vk = 0;
}

static BOOL VkPresenterMake(int mode) {
    static const u32 white = 0xFFFFFFFFu;
    VkPipeDesc d;
    if (!(mode == 2 ? Vk_InitD3d(sSdl.window, sSdl.vsync) : Vk_Init(sSdl.window, sSdl.vsync))) return FALSE;
    memset(&sVkP, 0, sizeof sVkP);
    memset(&d, 0, sizeof d);
    d.vs = kSpv_present_vs;
    d.vsBytes = sizeof kSpv_present_vs;
    d.fs = kSpv_present_fs;
    d.fsBytes = sizeof kSpv_present_fs;
    d.nSamplers = 1;
    d.ubo = TRUE;
    d.nColor = 1;
    d.color[0] = gVk.swapFmt;
    d.samples = 1;
    d.blend0 = 2;
    d.mask[0] = 0xF;
    d.stencilOp = VK_COMPARE_OP_ALWAYS;
    d.depthOp = VK_COMPARE_OP_ALWAYS;
    if (!Vk_Pipe(&sVkP.pipe, &d) ||
        !Vk_ImgCreate(&sVkP.white, VK_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        Vk_Shutdown();
        return FALSE;
    }
    Vk_ImgUpload(&sVkP.white, &white, 4);
    return TRUE;
}

int Platform_UseVk(int mode) {
    if (mode == sSdl.vk) return mode;
    if (sUiReset != NULL) sUiReset();
    if (sSdl.vk) {
        VkPresenterFree();
        if (!mode) {
            RemakeWindow(TRUE);
            CreateSdlRenderer();
        }
    }
    if (mode) {
        DestroyGl();
        DestroySdlRenderer();
        RemakeWindow(FALSE);
        if (VkPresenterMake(mode)) {
            sSdl.vk = mode;
            return mode;
        }
        RemakeWindow(TRUE);
        CreateSdlRenderer();
    }
    return 0;
}

int Platform_VkActive(void) {
    return sSdl.vk;
}

void Platform_SetVkCompose(PlatformVkComposeFn fn, void *user) {
    sSdl.vkCompose = fn;
    sSdl.vkComposeUser = user;
}

/* Uploads a screen's framebuffer (BGR555, rows top down) as an image. */
static void VkUpload(int i, const u16 *px, int w, int h) {
    static u32 rgba[1024 * 1024];
    VkImg *im = &sVkP.tex[i];
    int n = w * h, k;
    if ((size_t)n > sizeof rgba / sizeof rgba[0]) return;
    if (im->img == VK_NULL_HANDLE || im->w != w || im->h != h) {
        Vk_ImgFree(im);
        if (!Vk_ImgCreate(im, VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return;
    }
    for (k = 0; k < n; k++) {
        u32 c = px[k], r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31;
        rgba[k] = (r * 255 / 31) | ((g * 255 / 31) << 8) | ((b * 255 / 31) << 16) | 0xFF000000u;
    }
    Vk_ImgUpload(im, rgba, (size_t)n * 4);
}

static void VkQuad(VkImageView view, VkSampler smp, BOOL flip, const float tint[4], int x, int y, int w, int h) {
    VkSpan sp = Vk_Arena(sizeof(VkU_present));
    VkU_present *u = (VkU_present *)sp.ptr;
    VkTexBind t;
    float outW = (float)gVk.swapW, outH = (float)gVk.swapH;
    if (u == NULL) return;
    memset(u, 0, sizeof *u);
    u->uRect[0] = (float)x * 2.0f / outW - 1.0f;
    u->uRect[1] = (float)y * 2.0f / outH - 1.0f;
    u->uRect[2] = (float)w * 2.0f / outW;
    u->uRect[3] = (float)h * 2.0f / outH;
    memcpy(u->uTint, tint, sizeof u->uTint);
    u->uFlip = flip;
    t.view = view;
    t.sampler = smp;
    t.layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    Vk_Bind(&sVkP.pipe, sp, sizeof *u, &t, 1);
    Vk_Draw(4, 0);
}

/* Saves the window's picture as drawn so far. With `thumb`, only that part, scaled down. */
static void VkShot(const char *path, const SDL_Rect *thumb) {
    int w = 0, h = 0, x, y;
    BOOL bgr = FALSE;
    const u8 *p = Vk_FrameRead(&w, &h, &bgr);
    SDL_Rect r;
    u8 *px;
    if (p == NULL) return;
    r.x = r.y = 0;
    r.w = w;
    r.h = h;
    if (thumb != NULL) r = *thumb;
    if (r.x < 0 || r.y < 0 || r.w <= 0 || r.h <= 0 || r.x + r.w > w || r.y + r.h > h) return;
    px = (u8 *)malloc((size_t)r.w * (size_t)r.h * 3);
    if (px == NULL) return;
    for (y = 0; y < r.h; y++) {
        const u8 *s = p + ((size_t)(r.y + y) * (size_t)w + (size_t)r.x) * 4;
        u8 *o = px + (size_t)y * (size_t)r.w * 3;
        for (x = 0; x < r.w; x++, s += 4, o += 3) {
            o[0] = bgr ? s[0] : s[2];
            o[1] = s[1];
            o[2] = bgr ? s[2] : s[0];
        }
    }
    if (thumb != NULL) {
        SaveThumb(px, r.w * 3, r.w, r.h, path);
    } else {
        SavePicture(path, px, r.w * 3, r.w, r.h, FALSE);
    }
    free(px);
}

static void VkPresent(const u16 *top, const u16 *bottom, const u16 *tv, int tvW, int tvH, const CompositorFrame *frame) {
    static const float kBorder[4] = { 200.0f / 255.0f, 200.0f / 255.0f, 200.0f / 255.0f, 1.0f };
    PlatformVkScreens scr;
    BOOL composed = sSdl.vkCompose != NULL;
    int i, level = 0;
    memset(&scr, 0, sizeof scr);
    if (composed) {
        sSdl.vkCompose(sSdl.vkComposeUser, &scr);
        if (sSdl.glDown > 1) level = sSdl.glDown >= 4 ? 2 : 1;
    } else {
        VkUpload(PORT_SCREEN_TOP, top, PORT_SCREEN_W, PORT_SCREEN_H);
        VkUpload(PORT_SCREEN_BOTTOM, bottom, PORT_SCREEN_W, PORT_SCREEN_H);
        if (tv != NULL) VkUpload(PORT_SCREEN_TV, tv, tvW, tvH);
        for (i = 0; i < NSCREENS; i++) scr.img[i] = sVkP.tex[i].img ? &sVkP.tex[i] : NULL;
        if (tv == NULL) scr.img[PORT_SCREEN_TV] = NULL;
    }
    if (sSdl.nativePath[0] != '\0') {
        ShotScreen shot[NSCREENS];
        memset(shot, 0, sizeof shot);
        if (composed) {
            for (i = 0; i < NSCREENS; i++) {
                VkImg *im = (VkImg *)scr.img[i];
                const u8 *p = im != NULL ? Vk_ImgRead(im) : NULL;
                if (p == NULL) continue;
                ShotFromRgba(&shot[i], p, im->w, im->h, TRUE, im->fmt == VK_FORMAT_B8G8R8A8_UNORM);
                ShotBox(&shot[i], sSdl.glDown >= 4 ? 4 : sSdl.glDown > 1 ? 2 : 1);
            }
        } else {
            ShotScreens555(shot, top, bottom, tv, tvW, tvH);
        }
        NativeShot(frame, gVk.swapW, gVk.swapH, shot, sSdl.nativePath);
        sSdl.nativePath[0] = '\0';
    }
    /* Downsampling: the screens were drawn at glDown times their resolution. Mipmap level 1 (2x) or
     * 2 (4x) is the picture box-filtered back to that resolution. */
    for (i = 0; i < frame->count; i++) {
        VkImg *im = (VkImg *)scr.img[frame->views[i].screen];
        if (im == NULL) continue;
        if (level && im->mips > level) Vk_ImgMips(im);
        Vk_ImgTo(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
    }
    if (!Vk_FrameBegin()) {
        Vk_Flush(FALSE);
        return;
    }
    for (i = 0; i < frame->count; i++) {
        const CompositorView *v = &frame->views[i];
        VkImg *im = (VkImg *)scr.img[v->screen];
        float tint[4] = { 1.0f, 1.0f, 1.0f, 1.0f };
        if (im == NULL) continue;
        tint[3] = (float)v->alpha / 255.0f;
        VkQuad(level && im->mips > level ? im->mipView[level] : im->view, sSdl.linear ? gVk.linear : gVk.nearest, composed,
               tint, v->dst.x, v->dst.y, v->dst.w, v->dst.h);
        if (v->border) {
            const CompositorRect *d = &v->dst;
            VkQuad(sVkP.white.view, gVk.nearest, FALSE, kBorder, d->x - 1, d->y - 1, d->w + 2, 1);
            VkQuad(sVkP.white.view, gVk.nearest, FALSE, kBorder, d->x - 1, d->y + d->h, d->w + 2, 1);
            VkQuad(sVkP.white.view, gVk.nearest, FALSE, kBorder, d->x - 1, d->y, 1, d->h);
            VkQuad(sVkP.white.view, gVk.nearest, FALSE, kBorder, d->x + d->w, d->y, 1, d->h);
        }
    }
    if (sSdl.screenshotPath[0] != '\0') {
        VkShot(sSdl.screenshotPath, NULL);
        sSdl.screenshotPath[0] = '\0';
    }
    if (sSdl.thumbPath[0] != '\0') {
        SDL_Rect r = ThumbRect(frame, gVk.swapW, gVk.swapH);
        VkShot(sSdl.thumbPath, &r);
        sSdl.thumbPath[0] = '\0';
    }
    if (sIn.drawHook != NULL) sIn.drawHook(); /* menus, not in screenshots */
    UiShot();
    GlSwap();
}

static void VkPresentUi(void) {
    if (!Vk_FrameBegin()) {
        Vk_Flush(FALSE);
        return;
    }
    if (sSdl.screenshotPath[0] != '\0') {
        VkShot(sSdl.screenshotPath, NULL);
        sSdl.screenshotPath[0] = '\0';
    }
    if (sIn.drawHook != NULL) sIn.drawHook();
    UiShot();
    GlSwap();
}
#else
static void VkPresenterFree(void) {}
static void VkShot(const char *path, const SDL_Rect *thumb) {
    (void)path;
    (void)thumb;
}
static void VkPresent(const u16 *top, const u16 *bottom, const u16 *tv, int tvW, int tvH, const CompositorFrame *frame) {
    (void)top;
    (void)bottom;
    (void)tv;
    (void)tvW;
    (void)tvH;
    (void)frame;
}
static void VkPresentUi(void) {}
int Platform_UseVk(int mode) {
    (void)mode;
    return 0;
}
int Platform_VkActive(void) {
    return 0;
}
void Platform_SetVkCompose(PlatformVkComposeFn fn, void *user) {
    (void)fn;
    (void)user;
}
#endif

/* Downsampling for the software renderer: averages each d x d block of the tv screen into one pixel
 * with 8 bits a channel. */

static SDL_Texture *Downsample(const u16 *tv, int tvW, int tvH, int d) {
    int w = tvW / d, h = tvH / d, x, y, i, j;
    u32 area = (u32)(d * d);
    if (sSdl.tvSmall == NULL || sSdl.smallW != w || sSdl.smallH != h) {
        if (sSdl.tvSmall != NULL) SDL_DestroyTexture(sSdl.tvSmall);
        free(sSdl.smallPixels);
        sSdl.tvSmall = SDL_CreateTexture(sSdl.renderer, SDL_PIXELFORMAT_ARGB8888, SDL_TEXTUREACCESS_STREAMING, w, h);
        sSdl.smallPixels = (u32 *)malloc((size_t)w * (size_t)h * 4);
        if (sSdl.tvSmall == NULL || sSdl.smallPixels == NULL) {
            if (sSdl.tvSmall != NULL) SDL_DestroyTexture(sSdl.tvSmall);
            sSdl.tvSmall = NULL;
            return NULL;
        }
        SDL_SetTextureBlendMode(sSdl.tvSmall, SDL_BLENDMODE_BLEND);
        sSdl.smallW = w;
        sSdl.smallH = h;
    }
    SDL_SetTextureScaleMode(sSdl.tvSmall, sSdl.linear ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
    for (y = 0; y < h; y++) {
        u32 *out = sSdl.smallPixels + (size_t)y * (size_t)w;
        for (x = 0; x < w; x++) {
            u32 r = 0, g = 0, b = 0;
            for (j = 0; j < d; j++) {
                const u16 *p = tv + (size_t)(y * d + j) * (size_t)tvW + (size_t)x * (size_t)d;
                for (i = 0; i < d; i++) {
                    r += p[i] & 31;
                    g += (p[i] >> 5) & 31;
                    b += (p[i] >> 10) & 31;
                }
            }
            r = (r * 255 + area * 15) / (area * 31);
            g = (g * 255 + area * 15) / (area * 31);
            b = (b * 255 + area * 15) / (area * 31);
            out[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
        }
    }
    SDL_UpdateTexture(sSdl.tvSmall, NULL, sSdl.smallPixels, w * 4);
    return sSdl.tvSmall;
}

void Platform_Present(const u16 *top, const u16 *bottom, const u16 *tv, int tvW, int tvH,
                      const CompositorFrame *frame) {
    int i;
    if (sSdl.vk) {
        VkPresent(top, bottom, tv, tvW, tvH, frame);
        return;
    }
    if (sSdl.gl != NULL) {
        GlPresent(top, bottom, tv, tvW, tvH, frame);
        return;
    }
    SDL_Texture *tvTex;
    if (sSdl.scaleDirty) { /* Platform_SetLinearFilter */
        int k;
        for (k = 0; k <= PORT_SCREEN_COUNT; k++)
            if (sSdl.tex[k] != NULL) SDL_SetTextureScaleMode(sSdl.tex[k], sSdl.linear ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
        sSdl.scaleDirty = FALSE;
    }
    SDL_UpdateTexture(sSdl.tex[PORT_SCREEN_TOP], NULL, top, PORT_SCREEN_W * 2);
    SDL_UpdateTexture(sSdl.tex[PORT_SCREEN_BOTTOM], NULL, bottom, PORT_SCREEN_W * 2);
    if (tv != NULL && (tvW != sSdl.tvW || tvH != sSdl.tvH)) {
        /* The tv screen's size changes with its scale and aspect. */
        SDL_Texture *t =
            SDL_CreateTexture(sSdl.renderer, SDL_PIXELFORMAT_BGR555, SDL_TEXTUREACCESS_STREAMING, tvW, tvH);
        if (t != NULL) {
            SDL_SetTextureBlendMode(t, SDL_BLENDMODE_BLEND);
            SDL_SetTextureScaleMode(t, sSdl.linear ? SDL_ScaleModeLinear : SDL_ScaleModeNearest);
            SDL_DestroyTexture(sSdl.tex[PORT_SCREEN_TV]);
            sSdl.tex[PORT_SCREEN_TV] = t;
            sSdl.tvW = tvW;
            sSdl.tvH = tvH;
        } else {
            Port_Log("SDL_CreateTexture: %s\n", SDL_GetError());
            tv = NULL;
        }
    }
    if (tv != NULL) SDL_UpdateTexture(sSdl.tex[PORT_SCREEN_TV], NULL, tv, tvW * 2);
    tvTex = sSdl.tex[PORT_SCREEN_TV];
    if (tv != NULL && sSdl.tvDown > 1 && tvW % sSdl.tvDown == 0 && tvH % sSdl.tvDown == 0) {
        SDL_Texture *t = Downsample(tv, tvW, tvH, sSdl.tvDown);
        if (t != NULL) tvTex = t;
    }

    if (sSdl.nativePath[0] != '\0') {
        ShotScreen shot[NSCREENS];
        memset(shot, 0, sizeof shot);
        ShotScreens555(shot, top, bottom, tv, tvW, tvH);
        NativeShot(frame, frame->outW, frame->outH, shot, sSdl.nativePath);
        sSdl.nativePath[0] = '\0';
    }
    SDL_SetRenderDrawColor(sSdl.renderer, 0, 0, 0, 255);
    SDL_RenderClear(sSdl.renderer);
    for (i = 0; i < frame->count; i++) {
        const CompositorView *v = &frame->views[i];
        SDL_Rect dst;
        dst.x = v->dst.x;
        dst.y = v->dst.y;
        dst.w = v->dst.w;
        dst.h = v->dst.h;
        SDL_Texture *t = v->screen == PORT_SCREEN_TV ? tvTex : sSdl.tex[v->screen];
        SDL_SetTextureAlphaMod(t, v->alpha);
        SDL_RenderCopy(sSdl.renderer, t, NULL, &dst);
        if (v->border) {
            SDL_Rect b;
            b.x = dst.x - 1;
            b.y = dst.y - 1;
            b.w = dst.w + 2;
            b.h = dst.h + 2;
            SDL_SetRenderDrawColor(sSdl.renderer, 200, 200, 200, 255);
            SDL_RenderDrawRect(sSdl.renderer, &b);
        }
    }

    if (sSdl.screenshotPath[0] != '\0') {
        SaveScreenshot(frame->outW, frame->outH);
        sSdl.screenshotPath[0] = '\0';
    }
    if (sSdl.thumbPath[0] != '\0') {
        SdlThumbnail(frame, frame->outW, frame->outH);
        sSdl.thumbPath[0] = '\0';
    }
    if (sIn.drawHook != NULL) sIn.drawHook(); /* menus, not in screenshots */
    UiShot();
    SDL_RenderPresent(sSdl.renderer);
}

void PlatformSdl_PresentUi(void) {
    if (sSdl.vk) {
        VkPresentUi();
        return;
    }
    if (sSdl.gl != NULL) {
        int w = 0, h = 0;
        SDL_GL_GetDrawableSize(sSdl.window, &w, &h);
        glBindFramebuffer(GL_FRAMEBUFFER, 0);
        glViewport(0, 0, w, h);
        glDisable(GL_SCISSOR_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
        glClear(GL_COLOR_BUFFER_BIT);
        if (sSdl.screenshotPath[0] != '\0') {
            GlScreenshot(w, h, sSdl.screenshotPath);
            sSdl.screenshotPath[0] = '\0';
        }
        if (sIn.drawHook != NULL) sIn.drawHook();
        UiShot();
        GlSwap();
        return;
    }
    SDL_SetRenderDrawColor(sSdl.renderer, 0, 0, 0, 255);
    SDL_RenderClear(sSdl.renderer);
    if (sIn.drawHook != NULL) sIn.drawHook();
    if (sSdl.screenshotPath[0] != '\0') {
        int w, h;
        Platform_GetOutputSize(&w, &h);
        SaveScreenshot(w, h);
        sSdl.screenshotPath[0] = '\0';
    }
    UiShot();
    SDL_RenderPresent(sSdl.renderer);
}

void Platform_SetTvDownsample(int factor) {
    sSdl.tvDown = factor < 1 ? 1 : factor;
}

void Platform_SetGlDownsample(int factor) {
    sSdl.glDown = factor < 1 ? 1 : factor;
}

void Platform_SetVsync(BOOL vsync) {
    sSdl.vsync = vsync;
#ifdef RH_VULKAN
    if (sSdl.vk) {
        Vk_SetVsync(vsync);
        return;
    }
#endif
    if (sSdl.gl != NULL)
        SDL_GL_SetSwapInterval(vsync ? 1 : 0);
    else if (sSdl.renderer != NULL)
        SDL_RenderSetVSync(sSdl.renderer, vsync ? 1 : 0);
}

/* Applied in the next game frame (Platform_Present), just before the textures are drawn.
 * SDL_SetTextureScaleMode binds the texture behind the renderer's back, so if only a menu were
 * drawn after it, the menu's texture would not be bound again and the picture would be black. */
void Platform_SetLinearFilter(BOOL linear) {
    if (linear == sSdl.linear) return;
    sSdl.linear = linear;
    sSdl.scaleDirty = TRUE;
    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, linear ? "1" : "0");
}

double Platform_GetRefreshRate(void) {
    SDL_DisplayMode m;
    int d = sSdl.window != NULL ? SDL_GetWindowDisplayIndex(sSdl.window) : 0;
    if (d < 0) d = 0;
    if (SDL_GetCurrentDisplayMode(d, &m) == 0 && m.refresh_rate > 0) return (double)m.refresh_rate;
    return 60.0;
}

BOOL Platform_HasRenderer(int renderer) {
    /* Both are built in. If OpenGL 3.3 is missing, the hardware renderer falls back to software
     * when it starts (gl_gpu.c), and Port_GetRenderer reports that. */
    (void)renderer;
    return TRUE;
}

void PlatformSdl_RequestUiScreenshot(const char *path) {
    snprintf(sSdl.uiShotPath, sizeof(sSdl.uiShotPath), "%s", path);
}

void PlatformSdl_RequestThumbnail(const char *path) {
    snprintf(sSdl.thumbPath, sizeof(sSdl.thumbPath), "%s", path);
}

Uint64 PlatformSdl_CreateUiTexture(const void *rgba, int w, int h) {
#ifdef RH_VULKAN
    if (sSdl.vk) { /* a VkImg, which the menus' backend understands */
        VkImg *im = (VkImg *)calloc(1, sizeof *im);
        if (im == NULL) return 0;
        if (!Vk_ImgCreate(im, VK_FORMAT_R8G8B8A8_UNORM, w, h, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
            free(im);
            return 0;
        }
        Vk_ImgUpload(im, rgba, (size_t)w * (size_t)h * 4);
        return (Uint64)(uintptr_t)im;
    }
#endif
    if (sSdl.gl != NULL) {
        GLuint t = 0;
        glGenTextures(1, &t);
        if (t == 0) return 0;
        glBindTexture(GL_TEXTURE_2D, t);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
        return (Uint64)t;
    }
    if (sSdl.renderer != NULL) {
        SDL_Texture *t = SDL_CreateTexture(sSdl.renderer, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_STATIC, w, h);
        if (t == NULL) return 0;
        SDL_SetTextureScaleMode(t, SDL_ScaleModeLinear);
        SDL_UpdateTexture(t, NULL, rgba, w * 4);
        return (Uint64)(uintptr_t)t;
    }
    return 0;
}

void PlatformSdl_DestroyUiTexture(Uint64 tex) {
    if (tex == 0) return;
#ifdef RH_VULKAN
    if (sSdl.vk) {
        VkImg *im = (VkImg *)(uintptr_t)tex;
        Vk_ImgFree(im);
        free(im);
        return;
    }
#endif
    if (sSdl.gl != NULL) {
        GLuint t = (GLuint)tex;
        glDeleteTextures(1, &t);
    } else if (sSdl.renderer != NULL) {
        SDL_DestroyTexture((SDL_Texture *)(uintptr_t)tex);
    }
}

void Platform_RequestNativeScreenshot(const char *path) {
    snprintf(sSdl.nativePath, sizeof(sSdl.nativePath), "%s", path);
}

void Platform_RequestScreenshot(const char *path) {
    snprintf(sSdl.screenshotPath, sizeof(sSdl.screenshotPath), "%s", path);
}

/* ---- Time ---- */

u64 Platform_TicksNs(void) {
    u64 c = SDL_GetPerformanceCounter();
    return (c / sSdl.perfFreq) * 1000000000ull + (c % sSdl.perfFreq) * 1000000000ull / sSdl.perfFreq;
}

void Platform_SleepNs(u64 ns) {
    SDL_Delay((Uint32)(ns / 1000000ull));
}

/* ---- Audio: a queue of interleaved stereo s16 samples ---- */

static SDL_AudioDeviceID sAudioDev;
static int sAudioRate;

int Platform_AudioOpen(int rate) {
    SDL_AudioSpec want, have;
    SDL_zero(want);
    want.freq = rate;
    want.format = AUDIO_S16SYS;
    want.channels = 2;
    want.samples = 1024;
    sAudioDev = SDL_OpenAudioDevice(NULL, 0, &want, &have, 0);
    if (sAudioDev == 0) {
        Port_Log("audio: %s\n", SDL_GetError());
        return 0;
    }
    sAudioRate = have.freq;
    SDL_PauseAudioDevice(sAudioDev, 0);
    return sAudioRate;
}

void Platform_SetVolume(int percent) {
    sSdl.volume = percent < 0 ? 0 : percent > 100 ? 100 : percent;
}

void Platform_AudioQueue(const s16 *samples, int frames) {
    static s16 scaled[8192 * 2];
    if (!sAudioDev) return;
    if (sSdl.volume < 100 && frames <= 8192) {
        /* The main volume, squared so that its steps sound even. */
        int gain = sSdl.volume * sSdl.volume * 65536 / 10000, i;
        for (i = 0; i < frames * 2; i++) scaled[i] = (s16)(((s32)samples[i] * gain) >> 16);
        samples = scaled;
    }
    SDL_QueueAudio(sAudioDev, samples, (Uint32)frames * 4);
}

int Platform_AudioQueuedFrames(void) {
    return sAudioDev ? (int)(SDL_GetQueuedAudioSize(sAudioDev) / 4) : 0;
}
