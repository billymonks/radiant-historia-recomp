/* AMD FSR 3 and 4 for the Vulkan renderer (vk_fsr.cpp). Needs amd_fidelityfx_loader_vk.dll and
 * amd_fidelityfx_upscaler_vk.dll beside the program, loaded on first use. They pick FSR 4 on
 * Radeon chips that support it, else FSR 3.1. Without them the renderer uses FSR 1. */
#ifndef PORT_SDL2_VK_FSR_H
#define PORT_SDL2_VK_FSR_H

#include "vk_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Whether the libraries are present and loaded. Tries only once. */
BOOL VkFsr_Available(void);
/* Makes an upscaler from rw x rh to ow x oh, or keeps the current one if it has those sizes. Making
 * one waits for the device to be idle. Returns FALSE if there is none, and then does not try again. */
BOOL VkFsr_Size(int rw, int rh, int ow, int oh);
/* "FSR 3.1.4" or similar, or "" if there is no upscaler. */
const char *VkFsr_Name(void);
/* The next picture's offset, in its pixels (x to the right, y down). */
void VkFsr_Jitter(float *jx, float *jy);
/*
 * Records the upscale into the frame's commands, outside a pass.
 *
 * color, depth, motion, react: rw x rh images, moved to the layout for sampling.
 * motion: two floats a pixel, the previous position minus the current one, in pixels.
 * react: how little to trust the history, 0 to 1. May be NULL.
 * out: an ow x oh storage image, left in VK_IMAGE_LAYOUT_GENERAL.
 * jx, jy: the offset the picture was drawn with.
 * reset: ignore the previous pictures.
 * ms: the time since the last picture.
 */
BOOL VkFsr_Dispatch(VkImg *color, VkImg *depth, VkImg *motion, VkImg *react, VkImg *out, float jx, float jy, BOOL reset,
                    float ms);
void VkFsr_Shutdown(void);

#ifdef __cplusplus
}
#endif

#endif /* PORT_SDL2_VK_FSR_H */
