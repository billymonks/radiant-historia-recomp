/* Shared by the hardware renderers (gl_gpu.c, vk_gpu.c): the cache of decoded DS textures, and
 * the conversion of 3D lists to triangles. */
#ifndef PORT_SDL2_GPU_SHARED_H
#define PORT_SDL2_GPU_SHARED_H

#include <types.h>

#include "hw.h"

/* How the cache makes, fills and frees a renderer's textures. upload replaces the whole texture. */
typedef struct GpuTexBackend {
    u64 (*create)(int w, int h);
    void (*upload)(u64 tex, int w, int h, const u32 *rgba);
    void (*destroy)(u64 tex);
} GpuTexBackend;

typedef struct GpuTex {
    u32 key, pltt;
    u64 tex;         /* from GpuTexBackend.create */
    int w, h;
    u64 hash;
    u32 palLen;      /* palette bytes the texels use */
    u32 checked;     /* frame in which the texture was last checked */
    u32 gen, sig;    /* gen: the generation at which it was last found current. sig: where its data
                      * was mapped then. */
    u32 used;        /* frame in which it was last used */
    struct GpuTex *next;
} GpuTex;

void GpuTex_Init(const GpuTexBackend *back); /* empties the cache */
void GpuTex_Clear(void);
void GpuTex_Frame(void);
GpuTex *GpuTex_Get(u32 param, u32 pltt);
int GpuTex_Count(void);
/* Copies 3D texture memory (pal 0) or texture palette memory (pal 1) as currently mapped. */
void GpuTex_Read(int pal, u32 addr, u32 len, u8 *out);

typedef struct GpuVtx {
    float x, y, z, w, r, g, b, s, t;
} GpuVtx;

typedef struct GpuBatch {
    int first, count;
    u32 attr, tex, pltt; /* shared by every polygon in the batch */
    BOOL trans, wire;
} GpuBatch;

extern GpuVtx *gGpuVtx;
/* The x, y of each vertex in gGpuVtx in the previous picture, for a list with HwAccelList.prev. */
extern float *gGpuPrev;
extern GpuBatch *gGpuBatch;

void GpuBatch_Build(const HwAccel3d *f, const HwAccelList *l, int S, int *nv, int *nb);
void GpuBatch_Free(void);

/* RH_GLSTAT=1: every 600 3D frames, logs the time spent and the textures checked. */
typedef struct GpuStat {
    int on;
    u64 renderNs, readNs, composeNs, hashBytes, ipNs;
    u32 reads, hashes, uploads, frames, ipFrames;
} GpuStat;
extern GpuStat gGpuStat;

#endif /* PORT_SDL2_GPU_SHARED_H */
