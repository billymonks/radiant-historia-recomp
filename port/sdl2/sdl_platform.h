#ifndef PORT_SDL_PLATFORM_H
#define PORT_SDL_PLATFORM_H

/* What the SDL2 backend offers the front end (port/frontend: the launcher and menus). */
#include <SDL.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Returns nonzero if it used the event, which the game then does not see. */
typedef int (*PlatformSdlEventHook)(const SDL_Event *e);
/* Draws over the frame before it is shown. */
typedef void (*PlatformSdlDrawHook)(void);

/* Called before the presenter changes and before shutdown, to free what the menus made with the
 * old one. The draw hook can tell which one is active: PlatformSdl_Renderer is non-NULL for
 * SDL's, Platform_GlActive and Platform_VkActive nonzero for theirs. */
typedef void (*PlatformSdlResetHook)(void);

void PlatformSdl_SetUiHooks(PlatformSdlEventHook eventHook, PlatformSdlDrawHook drawHook);
void PlatformSdl_SetUiResetHook(PlatformSdlResetHook hook);
SDL_Window *PlatformSdl_Window(void);
/* Called with the new window when the platform recreates it, on a change between OpenGL and Vulkan
 * or Direct3D (RemakeWindow in sdl_platform.c). */
typedef void (*PlatformSdlWindowHook)(SDL_Window *window);
void PlatformSdl_SetWindowHook(PlatformSdlWindowHook hook);
SDL_Renderer *PlatformSdl_Renderer(void); /* NULL with the other presenters */
/* Shows a frame of the draw hook alone, on black (the launcher). */
void PlatformSdl_PresentUi(void);

/* Receives each picture that is saved: a screenshot, or a save state's small picture (thumb TRUE).
 * It is w x h, 3 bytes a pixel, blue first, rows top down and pitch bytes apart. The pixels are
 * only valid during the call. */
typedef void (*PlatformSdlPictureHook)(const char *path, BOOL thumb, const u8 *bgr, int pitch, int w, int h);
void PlatformSdl_SetPictureHook(PlatformSdlPictureHook hook);
/* Saves the next frame with the menus drawn, which Platform_RequestScreenshot leaves out. A PNG if
 * the name ends in .png, else a BMP. */
void PlatformSdl_RequestUiScreenshot(const char *path);
/* Saves a small picture of the next frame for a save state: the game's screens without bars or
 * menus, scaled down to fit 320x240. A PNG if the name ends in .png, else a BMP. */
void PlatformSdl_RequestThumbnail(const char *path);

/* Makes a picture from RGBA bytes for the menus to draw, as an ImTextureID for the current
 * presenter (an SDL_Texture, an OpenGL texture or a VkImg). Returns 0 on failure. Destroy it before
 * the presenter changes (the reset hook). */
Uint64 PlatformSdl_CreateUiTexture(const void *rgba, int w, int h);
void PlatformSdl_DestroyUiTexture(Uint64 tex);

/* Pad input names as in rh_port.ini: an SDL button name, "lefttrigger" or "righttrigger". */
int PlatformSdl_PadInputFromName(const char *name); /* -1 if unknown */
const char *PlatformSdl_PadInputName(int in);
#define PLATFORM_SDL_PAD_TRIGGER_L SDL_CONTROLLER_BUTTON_MAX
#define PLATFORM_SDL_PAD_TRIGGER_R (SDL_CONTROLLER_BUTTON_MAX + 1)

#ifdef __cplusplus
}
#endif

#endif /* PORT_SDL_PLATFORM_H */
