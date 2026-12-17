#ifndef PORT_SDL2_GL_GPU_H
#define PORT_SDL2_GL_GPU_H

#include <types.h>

/*
 * The PC's OpenGL renderer (docs/pc_runtime.md, "Renderers").
 *
 * Call GlGpu_Frame before each frame. It switches to the renderer PortConfig.renderer asks for and
 * applies the texture filter and internal resolution. If the renderer cannot start, the software
 * one stays, and Port_GetRenderer says so.
 */
void GlGpu_Frame(void);
/* The renderer in use: PORT_RENDERER_SOFTWARE or PORT_RENDERER_HARDWARE. */
int GlGpu_Active(void);
/* The hardware renderer's internal resolution: frame pixels per DS or tv pixel. */
int GlGpu_Scale(void);
/* Call before Port_Shutdown: switches to software and frees the GL objects. */
void GlGpu_Shutdown(void);
/* Whether the renderer needs the 3D engine's motion (hw_motion in hw.h), which FSR 3 / 4 on Vulkan
 * uses to upscale over time. */
int GlGpu_Motion(void);
/* The API in use: 0 OpenGL, 1 Vulkan, 2 Direct3D 11, or -1 for the software renderer. */
int GlGpu_Api(void);
/* The upscaler in use, for the settings screen: "FSR 3.1.4" or similar, "FSR 1", or "". */
const char *GlGpu_Upscaler(void);

#endif /* PORT_SDL2_GL_GPU_H */
