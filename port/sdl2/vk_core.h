/*
 * The PC backend's Vulkan device, swapchain and frame (vk_core.c), used by sdl_platform.c, vk_gpu.c
 * and frontend.cpp.
 *
 * Everything between two presents goes into one command buffer (Vk_Cmd), submitted by a present or
 * Vk_Flush. Images keep the layout they were last moved to (Vk_ImgTo). A pass runs from Vk_Begin to
 * Vk_End, with pushed descriptors (Vk_Bind) and its uniforms from the frame's arena (Vk_Arena).
 */
#ifndef PORT_SDL2_VK_CORE_H
#define PORT_SDL2_VK_CORE_H

#include <stddef.h>

#include <types.h>

#include "vk_api.h"

#ifdef __cplusplus
extern "C" {
#endif

#define VK_IMG_MIPS 3

typedef struct VkImg {
    VkImage img;
    VkImageView view;               /* the whole image (depth and stencil: both aspects) */
    VkImageView viewDepth;          /* the depth aspect alone, for sampling */
    VkImageView mipView[VK_IMG_MIPS]; /* one view per level, if there are several */
    VkFormat fmt;
    int w, h, mips, samples;
    VkImageLayout layout;
    VkDeviceMemory mem;
    VkDeviceSize memOff, memSize;
    void *chunk;
} VkImg;

typedef struct VkSpan {
    VkBuffer buf;
    VkDeviceSize off;
    void *ptr;
} VkSpan;

typedef struct VkPipeDesc {
    const u32 *vs, *fs;
    size_t vsBytes, fsBytes;
    int nSamplers;
    BOOL ubo;
    int nColor;
    VkFormat color[2];
    VkFormat depth;      /* VK_FORMAT_UNDEFINED: none */
    int samples;
    int blend0;          /* attachment 0: 0 none, 1 the DS's (keeps the larger alpha), 2 over */
    u8 mask[2];          /* VK_COLOR_COMPONENT_* of each attachment */
    BOOL depthTest, depthWrite;
    VkCompareOp depthOp;
    BOOL stencil;        /* keep, keep, replace; Vk_Stencil sets the reference and mask */
    VkCompareOp stencilOp;
    BOOL wire;
    int polyVtx;         /* 1: GpuVtx triangles. 2: the same with a second buffer of two floats a
                          * vertex (location 5). 0: the 4 vertices of a full-screen strip */
} VkPipeDesc;

typedef struct VkPipe {
    VkPipeline pipe;
    VkPipelineLayout layout;
} VkPipe;

typedef struct VkTexBind {
    VkImageView view;
    VkSampler sampler;
    VkImageLayout layout;
} VkTexBind;

typedef struct VkCoreInfo {
    VkInstance instance;
    VkPhysicalDevice phys;
    VkDevice dev;
    VkQueue queue;
    u32 family;
    VkFormat swapFmt;
    int swapW, swapH, nswap;
    VkSampler nearest, linear;
    VkSampler wrap[9];   /* linear, indexed by wrap S and wrap T (repeat, mirrored, clamp) */
    int maxSamples;
    char name[160];
    /* Direct3D 11 is in use (dx_core.cpp, Vk_InitD3d). The handles in this struct and in images are
     * then Direct3D objects, and the functions below call their Dx_ counterparts. */
    BOOL d3d;
    void *d3dDevice, *d3dContext; /* ID3D11Device, ID3D11DeviceContext */
} VkCoreInfo;
extern VkCoreInfo gVk;

BOOL Vk_Init(void *sdlWindow, BOOL vsync);
BOOL Vk_InitD3d(void *sdlWindow, BOOL vsync); /* FALSE if built without RH_D3D or there is no device */
void Vk_Shutdown(void);
BOOL Vk_Ready(void);
void Vk_SetVsync(BOOL vsync);
PFN_vkVoidFunction Vk_Loader(const char *name, void *user); /* for ImGui_ImplVulkan_LoadFunctions */

VkCommandBuffer Vk_Cmd(void);
void Vk_Flush(BOOL wait);
VkSpan Vk_Arena(VkDeviceSize size);
/* Calls fn(a, b) once no submitted commands can still use what it frees. */
void Vk_Defer(void (*fn)(u64 a, u64 b), u64 a, u64 b);

BOOL Vk_ImgCreate(VkImg *im, VkFormat fmt, int w, int h, int mips, int samples, VkImageUsageFlags usage);
void Vk_ImgFree(VkImg *im);
void Vk_ImgTo(VkImg *im, VkImageLayout layout);
void Vk_ImgUpload(VkImg *im, const void *px, size_t bytes); /* all of level 0; leaves the image
                                                             * ready to sample */
void Vk_ImgMips(VkImg *im);                                 /* makes the other levels from level 0 */
const u8 *Vk_ImgRead(VkImg *im);                            /* level 0's bytes; submits and waits */
const u8 *Vk_ImgReadAsync(VkImg *im);                       /* the same a frame late, without
                                                             * waiting; NULL until then */

BOOL Vk_Pipe(VkPipe *out, const VkPipeDesc *d);
void Vk_PipeFree(VkPipe *p);

/* Starts rendering into c0 (level `level0`), c1 and ds without clearing. Each may be NULL. */
void Vk_Begin(VkImg *c0, int level0, VkImg *c1, VkImg *ds, int w, int h);
void Vk_End(void);
void Vk_ClearColor(int attachment, const float rgba[4]);
void Vk_ClearDs(BOOL depth, float d, BOOL stencil, u32 s);
/* Binds a pipeline with its uniform block (size 0: none) and textures for the following draws. */
void Vk_Bind(const VkPipe *p, VkSpan ubo, size_t uboSize, const VkTexBind *tex, int ntex);
VkTexBind Vk_Tex(const VkImg *im, VkSampler s);
/* Sets the stencil reference and compare mask for the following draws. */
void Vk_Stencil(u32 ref, u32 cmp);
/* Sets the vertex buffers: GpuVtx at a and, if b is not NULL, two floats a vertex at b. */
void Vk_Vertices(VkSpan a, size_t aBytes, const VkSpan *b, size_t bBytes);
void Vk_Draw(u32 count, u32 first);

/* The window's picture. FrameBegin starts rendering into it, cleared to black, or returns FALSE
 * if it cannot. FrameEnd shows it. FrameRead, between the two, returns what is drawn so far, 4
 * bytes a pixel, rows top down (*bgr: blue first). */
BOOL Vk_FrameBegin(void);
void Vk_FrameEnd(void);
const u8 *Vk_FrameRead(int *w, int *h, BOOL *bgr);

#ifdef __cplusplus
}
#endif

#endif /* PORT_SDL2_VK_CORE_H */
