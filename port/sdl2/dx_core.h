/* Direct3D 11 behind vk_core.h's functions (dx_core.cpp), used when gVk.d3d is set. */
#ifndef PORT_SDL2_DX_CORE_H
#define PORT_SDL2_DX_CORE_H

#include "vk_core.h"

#ifdef __cplusplus
extern "C" {
#endif

BOOL Dx_Init(void *sdlWindow, BOOL vsync);
void Dx_Shutdown(void);
BOOL Dx_Ready(void);
void Dx_SetVsync(BOOL vsync);

void Dx_Flush(BOOL wait);
VkSpan Dx_Arena(VkDeviceSize size);

BOOL Dx_ImgCreate(VkImg *im, VkFormat fmt, int w, int h, int mips, int samples, VkImageUsageFlags usage);
void Dx_ImgFree(VkImg *im);
void Dx_ImgUpload(VkImg *im, const void *px, size_t bytes);
void Dx_ImgMips(VkImg *im);
const u8 *Dx_ImgRead(VkImg *im);
const u8 *Dx_ImgReadAsync(VkImg *im);

BOOL Dx_Pipe(VkPipe *out, const VkPipeDesc *d);
void Dx_PipeFree(VkPipe *p);

void Dx_Begin(VkImg *c0, int level0, VkImg *c1, VkImg *ds, int w, int h);
void Dx_End(void);
void Dx_ClearColor(int attachment, const float rgba[4]);
void Dx_ClearDs(BOOL depth, float d, BOOL stencil, u32 s);
void Dx_Bind(const VkPipe *p, VkSpan ubo, size_t uboSize, const VkTexBind *tex, int ntex);
void Dx_Stencil(u32 ref, u32 cmp);
void Dx_Vertices(VkSpan a, size_t aBytes, const VkSpan *b, size_t bBytes);
void Dx_Draw(u32 count, u32 first);

BOOL Dx_FrameBegin(void);
void Dx_FrameEnd(void);
const u8 *Dx_FrameRead(int *w, int *h, BOOL *bgr);

#ifdef __cplusplus
}
#endif

#endif /* PORT_SDL2_DX_CORE_H */
