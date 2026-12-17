#ifndef PORT_PLATFORM_H
#define PORT_PLATFORM_H

#include <types.h>

#include "port/compositor.h"
#include "port/input.h"

/* Backend interface, chosen at link time: port/sdl2 (PC) or port/dc (Dreamcast). */

typedef struct PlatformConfig {
    const char *title;
    int windowW, windowH; /* initial output size */
    BOOL fullscreen;
    BOOL vsync;
    BOOL linearFilter; /* FALSE = nearest-neighbour (sharp pixels) */
} PlatformConfig;

BOOL Platform_Init(const PlatformConfig *cfg);
void Platform_Shutdown(void);

/* Pumps OS events and samples input. */
void Platform_PollInput(PortHostInput *in);

/* Output size in pixels (the space CompositorFrame and pointer positions use). */
void Platform_GetOutputSize(int *w, int *h);
/* Resizes the window (ignored in fullscreen or on fixed-size targets). */
void Platform_SetWindowSize(int w, int h);
void Platform_SetFullscreen(BOOL fullscreen);
BOOL Platform_IsFullscreen(void);
void Platform_SetTitle(const char *title);

/* Draws both DS screens and the tv screen (`tv`, tvW x tvH) as the frame says and shows the
 * result. Pixels are BGR555 (red in the low bits, bit 15 ignored), rows tightly packed. */
void Platform_Present(const u16 *top, const u16 *bottom, const u16 *tv, int tvW, int tvH,
                      const CompositorFrame *frame);

/*
 * OpenGL (PC only, port/sdl2/gl_gpu.c). Platform_UseGl(TRUE) puts an OpenGL 3.3 core context on the
 * window and returns whether it worked; if not, SDL's renderer stays. Platform_Present then calls
 * the compose hook for the screens as GL textures (row 0 at the bottom, 0 = nothing to show), or
 * uploads the framebuffers if there is no hook.
 */
typedef struct PlatformGlScreens {
    unsigned tex[PORT_SCREEN_COUNT + 1]; /* GL texture names: top, bottom, tv screen */
} PlatformGlScreens;
typedef void (*PlatformGlComposeFn)(void *user, PlatformGlScreens *out);
BOOL Platform_UseGl(BOOL on);
BOOL Platform_GlActive(void);
void Platform_SetGlCompose(PlatformGlComposeFn fn, void *user);
/* Vulkan (PC only, RH_VULKAN, port/sdl2/vk_gpu.c). Works like OpenGL's: Platform_UseVk(TRUE)
 * puts a Vulkan swapchain on the window and returns whether it worked. The compose hook gives
 * VkImg pointers (row 0 at the bottom, NULL = nothing to show). */
typedef struct PlatformVkScreens {
    void *img[PORT_SCREEN_COUNT + 1]; /* VkImg *: top, bottom, tv screen */
} PlatformVkScreens;
typedef void (*PlatformVkComposeFn)(void *user, PlatformVkScreens *out);
/* mode: 0 off, 1 Vulkan, 2 Direct3D 11 (drawn through the same functions: vk_core.h). Both
 * give the mode now in use. */
int Platform_UseVk(int mode);
int Platform_VkActive(void);
void Platform_SetVkCompose(PlatformVkComposeFn fn, void *user);
/* The presenter's scaling of the screens to the window: bilinear or nearest (--linear) */
void Platform_SetLinearFilter(BOOL linear);

/* Saves the next presented frame as a BMP. */
void Platform_RequestScreenshot(const char *path);
/* PC: saves the next frame at the screens' own resolution, not the window's. The largest screen
 * is saved pixel for pixel and the others to its scale, without the bars around them. */
void Platform_RequestNativeScreenshot(const char *path);

/* Audio output: interleaved stereo s16. Open returns the actual rate (0 = no audio). */
int Platform_AudioOpen(int rate);
void Platform_AudioQueue(const s16 *samples, int frames);
int Platform_AudioQueuedFrames(void);

/* Monotonic clock and sleep. */
u64 Platform_TicksNs(void);
void Platform_SleepNs(u64 ns);

#ifndef PORT_PC
/* The display's refreshes (the Dreamcast): how many there have been, when the last was
 * (Platform_TicksNs) and the time between two, averaged. FALSE until the period is known, and
 * where it is not about 60 Hz (a 50 Hz display): the frames are then timed by the clock alone. */
BOOL Platform_DisplayClock(u32 *count, u64 *lastNs, u64 *periodNs);
/* After a frame, before the wait for the next one's turn: work that the time to spare can take */
void Platform_BeforePace(void);
/* Whether Platform_Present would not wait for the display's hardware to take the picture */
BOOL Platform_PictureRoom(void);
#endif

#ifdef PORT_PC
/* PC only (PORT_PC): settings the launcher and pause menu change while running. */
struct PortBindings;
/* Key and pad bindings (names as in input.h); xbox: in battle the pad's X/Y go by label. */
void Platform_SetBindings(const struct PortBindings *b, BOOL xbox);
/* background: the pad keeps working unfocused; ffToggle: the fast-forward key toggles */
void Platform_SetInputOptions(BOOL background, BOOL ffToggle);
BOOL Platform_HasFocus(void);
void Platform_SetVsync(BOOL vsync);
/* Main volume, 0 to 100, applied to what Platform_AudioQueue is given */
void Platform_SetVolume(int percent);
/* The tv screen is shown at its size divided by this (box-filtered: downsampling) */
void Platform_SetTvDownsample(int factor);
/* The hardware renderer's screens are drawn at this many times the size they are shown at
 * (downsampling), minified through their mipmaps */
void Platform_SetGlDownsample(int factor);
/* The refresh rate of the display the window is on, in Hz (60 when not known) */
double Platform_GetRefreshRate(void);
/* Whether the backend has the renderer (both are built in on the PC) */
BOOL Platform_HasRenderer(int renderer);
#endif

#endif /* PORT_PLATFORM_H */
