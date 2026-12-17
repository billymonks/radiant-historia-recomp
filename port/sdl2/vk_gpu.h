/* The Vulkan and Direct3D 11 renderer (vk_gpu.c, RH_VULKAN). GlGpu_Frame (gl_gpu.h) chooses
 * between it and OpenGL (PortConfig.api), and falls back to OpenGL if it cannot start. */
#ifndef PORT_SDL2_VK_GPU_H
#define PORT_SDL2_VK_GPU_H

#include <types.h>

BOOL VkGpu_Frame(int api); /* api: 1 Vulkan, 2 Direct3D 11 */ /* starts it if needed; FALSE if it cannot */
void VkGpu_Stop(void);
int VkGpu_On(void); /* 0, or the api in use */
int VkGpu_Scale(void);
void VkGpu_Shutdown(void);
/* Whether FSR 3 / 4 is in use (vk_fsr.h), which needs the motion of each vertex (hw_motion). */
BOOL VkGpu_Temporal(void);
/* The upscaler in use: "FSR 3.1.4" or similar, "FSR 1", or "" for none. */
const char *VkGpu_Upscaler(void);

#endif /* PORT_SDL2_VK_GPU_H */
