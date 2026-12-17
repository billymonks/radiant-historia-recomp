/*
 * The PC backend's Vulkan device, swapchain and frame (vk_core.h).
 *
 * Needs Vulkan 1.3 and VK_KHR_push_descriptor. The library is loaded when first used. The surface
 * is made from the window's native handle, so Windows only.
 *
 * There are two command buffers. Opening one waits for its earlier commands, and what those may
 * still use is freed after that (Vk_Defer). Each has an arena for vertices, uniforms and uploads.
 * Image memory comes from 64 MB chunks, first fit; large images get their own.
 *
 * RH_VKDEBUG=1: validation layer, messages on stderr.
 */
#ifdef RH_VULKAN

#include <SDL.h>
#include <SDL_syswm.h>
#include <SDL_vulkan.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port/log.h"
#include "vk_core.h"
#ifdef RH_D3D
#include "dx_core.h"
#define DX(call) \
    if (gVk.d3d) { \
        call; \
        return; \
    }
#define DXR(call) \
    if (gVk.d3d) return call;
#else
#define DX(call)
#define DXR(call)
#endif

PFN_vkGetInstanceProcAddr vkGetInstanceProcAddr;
PFN_vkCreateInstance vkCreateInstance;
PFN_vkEnumerateInstanceVersion vkEnumerateInstanceVersion;
#define VK_API_DEFINE(name) PFN_##name name;
VK_API_INSTANCE(VK_API_DEFINE)
VK_API_DEVICE(VK_API_DEFINE)
#undef VK_API_DEFINE

VkCoreInfo gVk;

#define SLOTS 2
/* Buffers Vk_ImgReadAsync reads the 3D picture back through. */
#define READ_BUFS 3
#define ARENA_BYTES (8u << 20)
#define ARENA_MAX 32
#define CHUNK_BYTES (64u << 20)
#define OWN_BYTES (8u << 20)
#define MAX_SWAP 8
#define MAX_TEX 4

typedef struct Defer {
    void (*fn)(u64 a, u64 b);
    u64 a, b;
} Defer;

typedef struct DeferList {
    Defer *v;
    int n, cap;
} DeferList;

typedef struct ArenaBuf {
    VkBuffer buf;
    VkDeviceMemory mem;
    u8 *ptr;
    VkDeviceSize size, used;
} ArenaBuf;

typedef struct Slot {
    VkCommandBuffer cmd;
    VkFence fence;
    BOOL submitted;
    u32 seq;          /* submissions made from this slot, to tell one from the next */
    VkSemaphore acq, done;
    ArenaBuf arena[ARENA_MAX];
    int narena, curArena;
    DeferList pend, sub; /* deferred since the slot was opened, and up to its last submit */
} Slot;

typedef struct Range {
    VkDeviceSize off, size;
} Range;

typedef struct Chunk {
    VkDeviceMemory mem;
    u32 type;
    VkDeviceSize size;
    Range *fr;
    int nfr, cap;
    BOOL own; /* holds a single image */
    struct Chunk *next;
} Chunk;

static struct {
    BOOL ready, libLoaded;
    SDL_Window *window;
    VkSurfaceKHR surface;
    VkSwapchainKHR swap;
    VkImage swapImg[MAX_SWAP];
    VkImageView swapView[MAX_SWAP];
    BOOL vsync, swapDirty;
    VkCommandPool pool;
    Slot slot[SLOTS];
    int cur;
    BOOL open, rendering;
    int rw, rh;
    u32 imgIndex;
    BOOL acqWait;      /* the acquired image's semaphore has not been waited for yet */
    VkFence acqFence;  /* waited on so the frame paces at the acquire (Vk_FrameBegin) */
    VkSemaphore acqSem;
    BOOL inFrame;
    VkPhysicalDeviceMemoryProperties memProps;
    VkBuffer readBuf;
    VkDeviceMemory readMem;
    u8 *readPtr;
    VkDeviceSize readSize;
    /* Vk_ImgReadAsync: the copy of one frame is collected on the next */
    VkBuffer aBuf[READ_BUFS];
    VkDeviceMemory aMem[READ_BUFS];
    u8 *aPtr[READ_BUFS];
    VkDeviceSize aSize[READ_BUFS];
    int aW[READ_BUFS], aH[READ_BUFS], aSlot[READ_BUFS];
    u32 aSeq[READ_BUFS];
    BOOL aFull[READ_BUFS];
    int aCur;
    VkDescriptorSetLayout setLayout[2][MAX_TEX + 1];
    VkPipelineLayout pipeLayout[2][MAX_TEX + 1];
    VkDebugUtilsMessengerEXT dbg;
    Chunk *chunks;
} S;

#define CHECK(call, what) \
    do { \
        VkResult r_ = (call); \
        if (r_ != VK_SUCCESS) { \
            Port_Log("Vulkan: %s: error %d\n", what, (int)r_); \
            return FALSE; \
        } \
    } while (0)

/* ==================================================================== */
/* Memory                                                               */
/* ==================================================================== */

static int MemType(u32 bits, VkMemoryPropertyFlags want) {
    u32 i;
    for (i = 0; i < S.memProps.memoryTypeCount; i++)
        if ((bits & (1u << i)) && (S.memProps.memoryTypes[i].propertyFlags & want) == want) return (int)i;
    return -1;
}

static BOOL ChunkNew(Chunk **out, u32 type, VkDeviceSize size, BOOL own) {
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    Chunk *c = (Chunk *)calloc(1, sizeof *c);
    if (!c) return FALSE;
    ai.allocationSize = size;
    ai.memoryTypeIndex = type;
    if (vkAllocateMemory(gVk.dev, &ai, NULL, &c->mem) != VK_SUCCESS) {
        free(c);
        return FALSE;
    }
    c->type = type;
    c->size = size;
    c->own = own;
    c->cap = 16;
    c->fr = (Range *)malloc(sizeof(Range) * (size_t)c->cap);
    c->fr[0].off = 0;
    c->fr[0].size = size;
    c->nfr = own ? 0 : 1;
    c->next = S.chunks;
    S.chunks = c;
    *out = c;
    return TRUE;
}

static void RangeInsert(Chunk *c, int at, VkDeviceSize off, VkDeviceSize size) {
    if (c->nfr == c->cap) {
        c->cap *= 2;
        c->fr = (Range *)realloc(c->fr, sizeof(Range) * (size_t)c->cap);
    }
    memmove(&c->fr[at + 1], &c->fr[at], sizeof(Range) * (size_t)(c->nfr - at));
    c->fr[at].off = off;
    c->fr[at].size = size;
    c->nfr++;
}

static BOOL MemAlloc(const VkMemoryRequirements *rq, VkImg *im) {
    int type = MemType(rq->memoryTypeBits, VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
    Chunk *c;
    int pass;
    if (type < 0) type = MemType(rq->memoryTypeBits, 0);
    if (type < 0) return FALSE;
    if (rq->size >= OWN_BYTES) {
        if (!ChunkNew(&c, (u32)type, rq->size, TRUE)) return FALSE;
        im->chunk = c;
        im->mem = c->mem;
        im->memOff = 0;
        im->memSize = rq->size;
        return TRUE;
    }
    for (pass = 0; pass < 2; pass++) {
        for (c = S.chunks; c; c = c->next) {
            int i;
            if (c->own || c->type != (u32)type) continue;
            for (i = 0; i < c->nfr; i++) {
                VkDeviceSize a = (c->fr[i].off + rq->alignment - 1) / rq->alignment * rq->alignment;
                VkDeviceSize end = c->fr[i].off + c->fr[i].size;
                if (a + rq->size > end) continue;
                /* Keep the part of the range before the image, and insert the part after it. */
                if (a > c->fr[i].off) {
                    c->fr[i].size = a - c->fr[i].off;
                    if (a + rq->size < end) RangeInsert(c, i + 1, a + rq->size, end - (a + rq->size));
                } else if (a + rq->size < end) {
                    c->fr[i].off = a + rq->size;
                    c->fr[i].size = end - (a + rq->size);
                } else {
                    memmove(&c->fr[i], &c->fr[i + 1], sizeof(Range) * (size_t)(c->nfr - i - 1));
                    c->nfr--;
                }
                im->chunk = c;
                im->mem = c->mem;
                im->memOff = a;
                im->memSize = rq->size;
                return TRUE;
            }
        }
        if (pass == 0 && !ChunkNew(&c, (u32)type, CHUNK_BYTES, FALSE)) return FALSE;
    }
    return FALSE;
}

static void MemFree(Chunk *c, VkDeviceSize off, VkDeviceSize size) {
    int i;
    if (c->own) {
        Chunk **pp = &S.chunks;
        while (*pp && *pp != c) pp = &(*pp)->next;
        if (*pp) *pp = c->next;
        vkFreeMemory(gVk.dev, c->mem, NULL);
        free(c->fr);
        free(c);
        return;
    }
    for (i = 0; i < c->nfr && c->fr[i].off < off; i++) {}
    RangeInsert(c, i, off, size);
    if (i + 1 < c->nfr && c->fr[i].off + c->fr[i].size == c->fr[i + 1].off) {
        c->fr[i].size += c->fr[i + 1].size;
        memmove(&c->fr[i + 1], &c->fr[i + 2], sizeof(Range) * (size_t)(c->nfr - i - 2));
        c->nfr--;
    }
    if (i > 0 && c->fr[i - 1].off + c->fr[i - 1].size == c->fr[i].off) {
        c->fr[i - 1].size += c->fr[i].size;
        memmove(&c->fr[i], &c->fr[i + 1], sizeof(Range) * (size_t)(c->nfr - i - 1));
        c->nfr--;
    }
}

static BOOL HostBuffer(VkDeviceSize size, VkBufferUsageFlags usage, VkBuffer *buf, VkDeviceMemory *mem, u8 **ptr) {
    VkBufferCreateInfo bi = { VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO };
    VkMemoryAllocateInfo ai = { VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO };
    VkMemoryRequirements rq;
    void *p = NULL;
    int type;
    bi.size = size;
    bi.usage = usage;
    bi.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    CHECK(vkCreateBuffer(gVk.dev, &bi, NULL, buf), "buffer");
    vkGetBufferMemoryRequirements(gVk.dev, *buf, &rq);
    /* Prefer cached memory for a buffer that is read back. Reading write-combined memory is much
     * slower. */
    type = -1;
    if (usage & VK_BUFFER_USAGE_TRANSFER_DST_BIT)
        type = MemType(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT |
                                              VK_MEMORY_PROPERTY_HOST_CACHED_BIT);
    if (type < 0) type = MemType(rq.memoryTypeBits, VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
    if (type < 0) return FALSE;
    ai.allocationSize = rq.size;
    ai.memoryTypeIndex = (u32)type;
    CHECK(vkAllocateMemory(gVk.dev, &ai, NULL, mem), "buffer memory");
    CHECK(vkBindBufferMemory(gVk.dev, *buf, *mem, 0), "buffer memory");
    CHECK(vkMapMemory(gVk.dev, *mem, 0, VK_WHOLE_SIZE, 0, &p), "buffer map");
    *ptr = (u8 *)p;
    return TRUE;
}

/* ==================================================================== */
/* Commands                                                             */
/* ==================================================================== */

static void DeferRun(DeferList *l) {
    int i;
    for (i = 0; i < l->n; i++) l->v[i].fn(l->v[i].a, l->v[i].b);
    l->n = 0;
}

static void DeferAdd(DeferList *l, Defer d) {
    if (l->n == l->cap) {
        l->cap = l->cap ? l->cap * 2 : 64;
        l->v = (Defer *)realloc(l->v, sizeof(Defer) * (size_t)l->cap);
    }
    l->v[l->n++] = d;
}

void Vk_Defer(void (*fn)(u64 a, u64 b), u64 a, u64 b) {
    Defer d;
    d.fn = fn;
    d.a = a;
    d.b = b;
    DeferAdd(&S.slot[S.cur].pend, d);
}

VkCommandBuffer Vk_Cmd(void) {
    Slot *s = &S.slot[S.cur];
    if (!S.open) {
        VkCommandBufferBeginInfo bi = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO };
        int i;
        if (s->submitted) {
            vkWaitForFences(gVk.dev, 1, &s->fence, VK_TRUE, UINT64_MAX);
            vkResetFences(gVk.dev, 1, &s->fence);
            s->submitted = FALSE;
            DeferRun(&s->sub);
        }
        for (i = 0; i < s->narena; i++) s->arena[i].used = 0;
        s->curArena = 0;
        vkResetCommandBuffer(s->cmd, 0);
        bi.flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
        vkBeginCommandBuffer(s->cmd, &bi);
        S.open = TRUE;
    }
    return s->cmd;
}

/* Submits the open command buffer. `done` is signalled when it has run. */
static void Submit(VkSemaphore done) {
    Slot *s = &S.slot[S.cur];
    VkSubmitInfo si = { VK_STRUCTURE_TYPE_SUBMIT_INFO };
    VkPipelineStageFlags stage = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
    VkResult r;
    int i;
    vkEndCommandBuffer(s->cmd);
    si.commandBufferCount = 1;
    si.pCommandBuffers = &s->cmd;
    if (S.acqWait) {
        si.waitSemaphoreCount = 1;
        si.pWaitSemaphores = &S.acqSem;
        si.pWaitDstStageMask = &stage;
        S.acqWait = FALSE;
    }
    if (done != VK_NULL_HANDLE) {
        si.signalSemaphoreCount = 1;
        si.pSignalSemaphores = &done;
    }
    r = vkQueueSubmit(gVk.queue, 1, &si, s->fence);
    if (r != VK_SUCCESS) Port_Log("Vulkan: submit: error %d\n", (int)r);
    else {
        s->submitted = TRUE;
        s->seq++;
    }
    for (i = 0; i < s->pend.n; i++) DeferAdd(&s->sub, s->pend.v[i]);
    s->pend.n = 0;
    S.open = FALSE;
    S.cur = (S.cur + 1) % SLOTS;
}

void Vk_Flush(BOOL wait) {
    DX(Dx_Flush(wait))
    int i;
    if (S.rendering) {
        Port_Log("Vulkan: flush while rendering\n");
        return;
    }
    if (S.open) Submit(VK_NULL_HANDLE);
    if (!wait) return;
    for (i = 0; i < SLOTS; i++)
        if (S.slot[i].submitted) vkWaitForFences(gVk.dev, 1, &S.slot[i].fence, VK_TRUE, UINT64_MAX);
}

VkSpan Vk_Arena(VkDeviceSize size) {
    DXR(Dx_Arena(size))
    Slot *s;
    VkSpan sp;
    ArenaBuf *a;
    Vk_Cmd();
    s = &S.slot[S.cur];
    memset(&sp, 0, sizeof sp);
    for (;;) {
        if (s->curArena == s->narena) {
            VkDeviceSize n = size > ARENA_BYTES ? size : ARENA_BYTES;
            if (s->narena == ARENA_MAX) return sp;
            a = &s->arena[s->narena];
            if (!HostBuffer(n, VK_BUFFER_USAGE_VERTEX_BUFFER_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT | VK_BUFFER_USAGE_TRANSFER_SRC_BIT,
                            &a->buf, &a->mem, &a->ptr))
                return sp;
            a->size = n;
            a->used = 0;
            s->narena++;
        }
        a = &s->arena[s->curArena];
        a->used = (a->used + 255) & ~(VkDeviceSize)255;
        if (a->used + size <= a->size) break;
        s->curArena++;
    }
    sp.buf = a->buf;
    sp.off = a->used;
    sp.ptr = a->ptr + a->used;
    a->used += size;
    return sp;
}

/* ==================================================================== */
/* Images                                                               */
/* ==================================================================== */

static VkImageAspectFlags Aspect(VkFormat f) {
    return f == VK_FORMAT_D32_SFLOAT_S8_UINT ? (VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT)
                                             : VK_IMAGE_ASPECT_COLOR_BIT;
}

static VkAccessFlags LayoutAccess(VkImageLayout l) {
    switch (l) {
    case VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL:
        return VK_ACCESS_COLOR_ATTACHMENT_READ_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL:
        return VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    case VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL:
        return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT;
    case VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL: return VK_ACCESS_SHADER_READ_BIT;
    case VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL: return VK_ACCESS_TRANSFER_READ_BIT;
    case VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL: return VK_ACCESS_TRANSFER_WRITE_BIT;
    case VK_IMAGE_LAYOUT_GENERAL: return VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT;
    default: return 0;
    }
}

static void Barrier(VkImage img, VkImageAspectFlags aspect, int level, int levels, VkImageLayout from, VkImageLayout to) {
    VkImageMemoryBarrier b = { VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER };
    b.srcAccessMask = LayoutAccess(from);
    b.dstAccessMask = LayoutAccess(to);
    b.oldLayout = from;
    b.newLayout = to;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.image = img;
    b.subresourceRange.aspectMask = aspect;
    b.subresourceRange.baseMipLevel = (u32)level;
    b.subresourceRange.levelCount = (u32)levels;
    b.subresourceRange.layerCount = 1;
    vkCmdPipelineBarrier(Vk_Cmd(), VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, 0, NULL, 0,
                         NULL, 1, &b);
}

void Vk_ImgTo(VkImg *im, VkImageLayout layout) {
    DX(im->layout = layout)
    if (!im->img || im->layout == layout) return;
    if (S.rendering) Port_Log("Vulkan: layout change while rendering\n");
    Barrier(im->img, Aspect(im->fmt), 0, im->mips, im->layout, layout);
    im->layout = layout;
}

static BOOL View(VkImageView *out, VkImage img, VkFormat fmt, VkImageAspectFlags aspect, int level, int levels) {
    VkImageViewCreateInfo vi = { VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO };
    vi.image = img;
    vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
    vi.format = fmt;
    vi.subresourceRange.aspectMask = aspect;
    vi.subresourceRange.baseMipLevel = (u32)level;
    vi.subresourceRange.levelCount = (u32)levels;
    vi.subresourceRange.layerCount = 1;
    CHECK(vkCreateImageView(gVk.dev, &vi, NULL, out), "image view");
    return TRUE;
}

static void ImgFreeNow(u64 a, u64 b) {
    VkImg *im = (VkImg *)(uintptr_t)a;
    int i;
    (void)b;
    if (im->view) vkDestroyImageView(gVk.dev, im->view, NULL);
    if (im->viewDepth) vkDestroyImageView(gVk.dev, im->viewDepth, NULL);
    for (i = 0; i < VK_IMG_MIPS; i++)
        if (im->mipView[i]) vkDestroyImageView(gVk.dev, im->mipView[i], NULL);
    if (im->img) vkDestroyImage(gVk.dev, im->img, NULL);
    if (im->chunk) MemFree((Chunk *)im->chunk, im->memOff, im->memSize);
    free(im);
}

void Vk_ImgFree(VkImg *im) {
    DX(Dx_ImgFree(im))
    VkImg *copy;
    if (!im->img) {
        memset(im, 0, sizeof *im);
        return;
    }
    copy = (VkImg *)malloc(sizeof *copy);
    *copy = *im;
    memset(im, 0, sizeof *im);
    Vk_Defer(ImgFreeNow, (u64)(uintptr_t)copy, 0);
}

BOOL Vk_ImgCreate(VkImg *im, VkFormat fmt, int w, int h, int mips, int samples, VkImageUsageFlags usage) {
    DXR(Dx_ImgCreate(im, fmt, w, h, mips, samples, usage))
    VkImageCreateInfo ci = { VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO };
    VkMemoryRequirements rq;
    VkImageAspectFlags aspect = Aspect(fmt);
    int i;
    memset(im, 0, sizeof *im);
    ci.imageType = VK_IMAGE_TYPE_2D;
    ci.format = fmt;
    ci.extent.width = (u32)w;
    ci.extent.height = (u32)h;
    ci.extent.depth = 1;
    ci.mipLevels = (u32)mips;
    ci.arrayLayers = 1;
    ci.samples = (VkSampleCountFlagBits)samples;
    ci.tiling = VK_IMAGE_TILING_OPTIMAL;
    ci.usage = usage;
    ci.sharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.initialLayout = VK_IMAGE_LAYOUT_UNDEFINED;
    CHECK(vkCreateImage(gVk.dev, &ci, NULL, &im->img), "image");
    im->fmt = fmt;
    im->w = w;
    im->h = h;
    im->mips = mips;
    im->samples = samples;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    vkGetImageMemoryRequirements(gVk.dev, im->img, &rq);
    if (!MemAlloc(&rq, im) || vkBindImageMemory(gVk.dev, im->img, im->mem, im->memOff) != VK_SUCCESS) {
        Port_Log("Vulkan: no memory for a %d x %d image\n", w, h);
        ImgFreeNow((u64)(uintptr_t)memcpy(malloc(sizeof *im), im, sizeof *im), 0);
        memset(im, 0, sizeof *im);
        return FALSE;
    }
    if (!View(&im->view, im->img, fmt, aspect, 0, mips)) return FALSE;
    if (aspect & VK_IMAGE_ASPECT_DEPTH_BIT) {
        if (!View(&im->viewDepth, im->img, fmt, VK_IMAGE_ASPECT_DEPTH_BIT, 0, 1)) return FALSE;
    }
    if (mips > 1) {
        for (i = 0; i < mips && i < VK_IMG_MIPS; i++)
            if (!View(&im->mipView[i], im->img, fmt, aspect, i, 1)) return FALSE;
    }
    return TRUE;
}

void Vk_ImgUpload(VkImg *im, const void *px, size_t bytes) {
    DX(Dx_ImgUpload(im, px, bytes))
    VkSpan sp = Vk_Arena(bytes);
    VkBufferImageCopy r;
    if (!sp.ptr || !im->img) return;
    memcpy(sp.ptr, px, bytes);
    Vk_ImgTo(im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    memset(&r, 0, sizeof r);
    r.bufferOffset = sp.off;
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.layerCount = 1;
    r.imageExtent.width = (u32)im->w;
    r.imageExtent.height = (u32)im->h;
    r.imageExtent.depth = 1;
    vkCmdCopyBufferToImage(Vk_Cmd(), sp.buf, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, 1, &r);
    Vk_ImgTo(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

void Vk_ImgMips(VkImg *im) {
    DX(Dx_ImgMips(im))
    int i;
    if (im->mips < 2) return;
    Vk_ImgTo(im, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL);
    for (i = 1; i < im->mips; i++) {
        VkImageBlit b;
        Barrier(im->img, VK_IMAGE_ASPECT_COLOR_BIT, i - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
        memset(&b, 0, sizeof b);
        b.srcSubresource.aspectMask = b.dstSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
        b.srcSubresource.layerCount = b.dstSubresource.layerCount = 1;
        b.srcSubresource.mipLevel = (u32)(i - 1);
        b.dstSubresource.mipLevel = (u32)i;
        b.srcOffsets[1].x = im->w >> (i - 1) > 0 ? im->w >> (i - 1) : 1;
        b.srcOffsets[1].y = im->h >> (i - 1) > 0 ? im->h >> (i - 1) : 1;
        b.srcOffsets[1].z = 1;
        b.dstOffsets[1].x = im->w >> i > 0 ? im->w >> i : 1;
        b.dstOffsets[1].y = im->h >> i > 0 ? im->h >> i : 1;
        b.dstOffsets[1].z = 1;
        vkCmdBlitImage(Vk_Cmd(), im->img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, im->img, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                       1, &b, VK_FILTER_LINEAR);
    }
    Barrier(im->img, VK_IMAGE_ASPECT_COLOR_BIT, im->mips - 1, 1, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
            VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    im->layout = VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL;
    Vk_ImgTo(im, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL);
}

static BOOL ReadReserve(VkDeviceSize n) {
    if (S.readSize >= n) return TRUE;
    vkDeviceWaitIdle(gVk.dev);
    if (S.readBuf) vkDestroyBuffer(gVk.dev, S.readBuf, NULL);
    if (S.readMem) vkFreeMemory(gVk.dev, S.readMem, NULL);
    S.readBuf = VK_NULL_HANDLE;
    S.readMem = VK_NULL_HANDLE;
    S.readSize = 0;
    if (!HostBuffer(n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &S.readBuf, &S.readMem, &S.readPtr)) return FALSE;
    S.readSize = n;
    return TRUE;
}

static void CopyOutTo(VkBuffer dst, VkImage img, int w, int h) {
    VkBufferImageCopy r;
    memset(&r, 0, sizeof r);
    r.imageSubresource.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    r.imageSubresource.layerCount = 1;
    r.imageExtent.width = (u32)w;
    r.imageExtent.height = (u32)h;
    r.imageExtent.depth = 1;
    vkCmdCopyImageToBuffer(Vk_Cmd(), img, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, dst, 1, &r);
}

static void CopyOut(VkImage img, int w, int h) { CopyOutTo(S.readBuf, img, w, h); }

/* Room for one picture in buffer i. */
static BOOL AsyncReserve(int i, VkDeviceSize n) {
    if (S.aSize[i] >= n) return TRUE;
    vkDeviceWaitIdle(gVk.dev);
    if (S.aBuf[i]) vkDestroyBuffer(gVk.dev, S.aBuf[i], NULL);
    if (S.aMem[i]) vkFreeMemory(gVk.dev, S.aMem[i], NULL);
    S.aBuf[i] = VK_NULL_HANDLE;
    S.aMem[i] = VK_NULL_HANDLE;
    S.aSize[i] = 0;
    S.aFull[i] = FALSE;
    if (!HostBuffer(n, VK_BUFFER_USAGE_TRANSFER_DST_BIT, &S.aBuf[i], &S.aMem[i], &S.aPtr[i])) return FALSE;
    S.aSize[i] = n;
    return TRUE;
}

/* Level 0's bytes a frame or two old, without waiting. NULL until a copy is done. */
const u8 *Vk_ImgReadAsync(VkImg *im) {
    DXR(Dx_ImgReadAsync(im))
    VkDeviceSize need = (VkDeviceSize)im->w * (VkDeviceSize)im->h * 4;
    int cur = S.aCur, k;
    const u8 *out = NULL;
    if (!im->img || !AsyncReserve(cur, need)) return NULL;
    Vk_End();
    Vk_ImgTo(im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CopyOutTo(S.aBuf[cur], im->img, im->w, im->h);
    S.aFull[cur] = TRUE;
    S.aW[cur] = im->w;
    S.aH[cur] = im->h;
    S.aSlot[cur] = S.cur;
    /* On its own, so the fence covers the copy and not the present. */
    Vk_Flush(FALSE);
    S.aSeq[cur] = S.slot[S.aSlot[cur]].seq;
    /* The newest copy that is done, never waiting. The caller keeps its picture if none is. */
    for (k = 1; k < READ_BUFS; k++) {
        int b = (cur + READ_BUFS - k) % READ_BUFS, sl;
        if (!S.aFull[b] || S.aW[b] != im->w || S.aH[b] != im->h) continue;
        sl = S.aSlot[b];
        if (!S.slot[sl].submitted || S.slot[sl].seq != S.aSeq[b] ||
            vkWaitForFences(gVk.dev, 1, &S.slot[sl].fence, VK_TRUE, 0) == VK_SUCCESS) {
            out = S.aPtr[b];
            break;
        }
    }
    S.aCur = (cur + 1) % READ_BUFS;
    return out;
}

const u8 *Vk_ImgRead(VkImg *im) {
    DXR(Dx_ImgRead(im))
    if (!im->img || !ReadReserve((VkDeviceSize)im->w * (VkDeviceSize)im->h * 4)) return NULL;
    Vk_ImgTo(im, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CopyOut(im->img, im->w, im->h);
    Vk_Flush(TRUE);
    return S.readPtr;
}

/* ==================================================================== */
/* Pipelines                                                            */
/* ==================================================================== */

static VkPipelineLayout PipeLayout(BOOL ubo, int ntex) {
    VkDescriptorSetLayoutBinding b[MAX_TEX + 1];
    VkDescriptorSetLayoutCreateInfo li = { VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO };
    VkPipelineLayoutCreateInfo pi = { VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO };
    int n = 0, i;
    if (ntex > MAX_TEX) return VK_NULL_HANDLE;
    if (S.pipeLayout[ubo][ntex]) return S.pipeLayout[ubo][ntex];
    memset(b, 0, sizeof b);
    if (ubo) {
        b[n].binding = 0;
        b[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        b[n].descriptorCount = 1;
        b[n].stageFlags = VK_SHADER_STAGE_VERTEX_BIT | VK_SHADER_STAGE_FRAGMENT_BIT;
        n++;
    }
    for (i = 0; i < ntex; i++, n++) {
        b[n].binding = (u32)(i + 1);
        b[n].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        b[n].descriptorCount = 1;
        b[n].stageFlags = VK_SHADER_STAGE_FRAGMENT_BIT;
    }
    li.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
    li.bindingCount = (u32)n;
    li.pBindings = b;
    if (vkCreateDescriptorSetLayout(gVk.dev, &li, NULL, &S.setLayout[ubo][ntex]) != VK_SUCCESS) return VK_NULL_HANDLE;
    pi.setLayoutCount = 1;
    pi.pSetLayouts = &S.setLayout[ubo][ntex];
    if (vkCreatePipelineLayout(gVk.dev, &pi, NULL, &S.pipeLayout[ubo][ntex]) != VK_SUCCESS) return VK_NULL_HANDLE;
    return S.pipeLayout[ubo][ntex];
}

BOOL Vk_Pipe(VkPipe *out, const VkPipeDesc *d) {
    DXR(Dx_Pipe(out, d))
    VkShaderModuleCreateInfo mi = { VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO };
    VkShaderModule vs = VK_NULL_HANDLE, fs = VK_NULL_HANDLE;
    VkPipelineShaderStageCreateInfo st[2];
    VkPipelineVertexInputStateCreateInfo vi = { VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO };
    static const VkVertexInputBindingDescription vb[2] = { { 0, 36, VK_VERTEX_INPUT_RATE_VERTEX },
                                                           { 1, 8, VK_VERTEX_INPUT_RATE_VERTEX } };
    static const VkVertexInputAttributeDescription va[6] = {
        { 0, 0, VK_FORMAT_R32G32_SFLOAT, 0 }, { 1, 0, VK_FORMAT_R32_SFLOAT, 8 },    { 2, 0, VK_FORMAT_R32_SFLOAT, 12 },
        { 3, 0, VK_FORMAT_R32G32B32_SFLOAT, 16 }, { 4, 0, VK_FORMAT_R32G32_SFLOAT, 28 }, { 5, 1, VK_FORMAT_R32G32_SFLOAT, 0 },
    };
    VkPipelineInputAssemblyStateCreateInfo ia = { VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO };
    VkPipelineViewportStateCreateInfo vp = { VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO };
    VkPipelineRasterizationStateCreateInfo rs = { VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO };
    VkPipelineMultisampleStateCreateInfo ms = { VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO };
    VkPipelineDepthStencilStateCreateInfo ds = { VK_STRUCTURE_TYPE_PIPELINE_DEPTH_STENCIL_STATE_CREATE_INFO };
    VkPipelineColorBlendAttachmentState ba[2];
    VkPipelineColorBlendStateCreateInfo cb = { VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO };
    static const VkDynamicState dyn[5] = { VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR, VK_DYNAMIC_STATE_STENCIL_REFERENCE,
                                           VK_DYNAMIC_STATE_STENCIL_COMPARE_MASK, VK_DYNAMIC_STATE_STENCIL_WRITE_MASK };
    VkPipelineDynamicStateCreateInfo dy = { VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO };
    VkPipelineRenderingCreateInfo ri = { VK_STRUCTURE_TYPE_PIPELINE_RENDERING_CREATE_INFO };
    VkGraphicsPipelineCreateInfo pi = { VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO };
    VkResult r;
    int i;
    memset(out, 0, sizeof *out);
    out->layout = PipeLayout(d->ubo != 0, d->nSamplers);
    if (!out->layout) return FALSE;
    mi.codeSize = d->vsBytes;
    mi.pCode = d->vs;
    CHECK(vkCreateShaderModule(gVk.dev, &mi, NULL, &vs), "vertex shader");
    mi.codeSize = d->fsBytes;
    mi.pCode = d->fs;
    if (vkCreateShaderModule(gVk.dev, &mi, NULL, &fs) != VK_SUCCESS) {
        vkDestroyShaderModule(gVk.dev, vs, NULL);
        return FALSE;
    }
    memset(st, 0, sizeof st);
    st[0].sType = st[1].sType = VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;
    st[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
    st[0].module = vs;
    st[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
    st[1].module = fs;
    st[0].pName = st[1].pName = "main";
    if (d->polyVtx) {
        vi.vertexBindingDescriptionCount = d->polyVtx == 2 ? 2 : 1;
        vi.pVertexBindingDescriptions = vb;
        vi.vertexAttributeDescriptionCount = d->polyVtx == 2 ? 6 : 5;
        vi.pVertexAttributeDescriptions = va;
    }
    ia.topology = d->polyVtx ? VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST : VK_PRIMITIVE_TOPOLOGY_TRIANGLE_STRIP;
    vp.viewportCount = 1;
    vp.scissorCount = 1;
    rs.polygonMode = d->wire ? VK_POLYGON_MODE_LINE : VK_POLYGON_MODE_FILL;
    rs.cullMode = VK_CULL_MODE_NONE;
    rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
    rs.lineWidth = 1.0f;
    ms.rasterizationSamples = (VkSampleCountFlagBits)(d->samples > 1 ? d->samples : 1);
    ds.depthTestEnable = d->depthTest;
    ds.depthWriteEnable = d->depthWrite;
    ds.depthCompareOp = d->depthOp;
    ds.stencilTestEnable = d->stencil;
    ds.front.failOp = VK_STENCIL_OP_KEEP;
    ds.front.depthFailOp = VK_STENCIL_OP_KEEP;
    ds.front.passOp = VK_STENCIL_OP_REPLACE;
    ds.front.compareOp = d->stencilOp;
    ds.back = ds.front;
    memset(ba, 0, sizeof ba);
    for (i = 0; i < d->nColor; i++) ba[i].colorWriteMask = d->mask[i];
    if (d->blend0) {
        ba[0].blendEnable = VK_TRUE;
        ba[0].srcColorBlendFactor = VK_BLEND_FACTOR_SRC_ALPHA;
        ba[0].dstColorBlendFactor = VK_BLEND_FACTOR_ONE_MINUS_SRC_ALPHA;
        ba[0].colorBlendOp = VK_BLEND_OP_ADD;
        ba[0].srcAlphaBlendFactor = VK_BLEND_FACTOR_ONE;
        ba[0].dstAlphaBlendFactor = d->blend0 == 1 ? VK_BLEND_FACTOR_ONE : VK_BLEND_FACTOR_ZERO;
        ba[0].alphaBlendOp = d->blend0 == 1 ? VK_BLEND_OP_MAX : VK_BLEND_OP_ADD;
    }
    cb.attachmentCount = (u32)d->nColor;
    cb.pAttachments = ba;
    dy.dynamicStateCount = 5;
    dy.pDynamicStates = dyn;
    ri.colorAttachmentCount = (u32)d->nColor;
    ri.pColorAttachmentFormats = d->color;
    ri.depthAttachmentFormat = d->depth;
    ri.stencilAttachmentFormat = d->depth;
    pi.pNext = &ri;
    pi.stageCount = 2;
    pi.pStages = st;
    pi.pVertexInputState = &vi;
    pi.pInputAssemblyState = &ia;
    pi.pViewportState = &vp;
    pi.pRasterizationState = &rs;
    pi.pMultisampleState = &ms;
    pi.pDepthStencilState = &ds;
    pi.pColorBlendState = &cb;
    pi.pDynamicState = &dy;
    pi.layout = out->layout;
    r = vkCreateGraphicsPipelines(gVk.dev, VK_NULL_HANDLE, 1, &pi, NULL, &out->pipe);
    vkDestroyShaderModule(gVk.dev, vs, NULL);
    vkDestroyShaderModule(gVk.dev, fs, NULL);
    if (r != VK_SUCCESS) {
        Port_Log("Vulkan: pipeline: error %d\n", (int)r);
        out->pipe = VK_NULL_HANDLE;
        return FALSE;
    }
    return TRUE;
}

static void PipeFreeNow(u64 a, u64 b) {
    (void)b;
    vkDestroyPipeline(gVk.dev, (VkPipeline)a, NULL);
}

void Vk_PipeFree(VkPipe *p) {
    DX(Dx_PipeFree(p))
    if (p->pipe) Vk_Defer(PipeFreeNow, (u64)p->pipe, 0);
    memset(p, 0, sizeof *p);
}

/* ==================================================================== */
/* Rendering                                                            */
/* ==================================================================== */

static void BeginViews(VkImageView c0, VkImageView c1, VkImageView dsv, int w, int h, BOOL clear) {
    VkRenderingInfo ri = { VK_STRUCTURE_TYPE_RENDERING_INFO };
    VkRenderingAttachmentInfo ca[2], da;
    VkViewport vp;
    VkRect2D sc;
    VkCommandBuffer cmd = Vk_Cmd();
    int n = 0;
    memset(ca, 0, sizeof ca);
    memset(&da, 0, sizeof da);
    if (c0) {
        ca[n].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[n].imageView = c0;
        ca[n].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[n].loadOp = clear ? VK_ATTACHMENT_LOAD_OP_CLEAR : VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ca[n].clearValue.color.float32[3] = 1.0f;
        n++;
    }
    if (c1) {
        ca[n].sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        ca[n].imageView = c1;
        ca[n].imageLayout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
        ca[n].loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        ca[n].storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        n++;
    }
    ri.renderArea.extent.width = (u32)w;
    ri.renderArea.extent.height = (u32)h;
    ri.layerCount = 1;
    ri.colorAttachmentCount = (u32)n;
    ri.pColorAttachments = ca;
    if (dsv) {
        da.sType = VK_STRUCTURE_TYPE_RENDERING_ATTACHMENT_INFO;
        da.imageView = dsv;
        da.imageLayout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
        da.loadOp = VK_ATTACHMENT_LOAD_OP_LOAD;
        da.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        ri.pDepthAttachment = &da;
        ri.pStencilAttachment = &da;
    }
    vkCmdBeginRendering(cmd, &ri);
    vp.x = vp.y = 0.0f;
    vp.width = (float)w;
    vp.height = (float)h;
    vp.minDepth = 0.0f;
    vp.maxDepth = 1.0f;
    sc.offset.x = sc.offset.y = 0;
    sc.extent = ri.renderArea.extent;
    vkCmdSetViewport(cmd, 0, 1, &vp);
    vkCmdSetScissor(cmd, 0, 1, &sc);
    S.rendering = TRUE;
    S.rw = w;
    S.rh = h;
}

void Vk_Begin(VkImg *c0, int level0, VkImg *c1, VkImg *ds, int w, int h) {
    DX(Dx_Begin(c0, level0, c1, ds, w, h))
    if (c0) Vk_ImgTo(c0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (c1) Vk_ImgTo(c1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    if (ds) Vk_ImgTo(ds, VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL);
    BeginViews(c0 ? (c0->mips > 1 ? c0->mipView[level0] : c0->view) : VK_NULL_HANDLE, c1 ? c1->view : VK_NULL_HANDLE,
               ds ? ds->view : VK_NULL_HANDLE, w, h, FALSE);
}

void Vk_End(void) {
    DX(Dx_End())
    if (!S.rendering) return;
    vkCmdEndRendering(Vk_Cmd());
    S.rendering = FALSE;
}

static VkClearRect WholeRect(void) {
    VkClearRect r;
    memset(&r, 0, sizeof r);
    r.rect.extent.width = (u32)S.rw;
    r.rect.extent.height = (u32)S.rh;
    r.layerCount = 1;
    return r;
}

void Vk_ClearColor(int attachment, const float rgba[4]) {
    DX(Dx_ClearColor(attachment, rgba))
    VkClearAttachment a;
    VkClearRect r = WholeRect();
    memset(&a, 0, sizeof a);
    a.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    a.colorAttachment = (u32)attachment;
    memcpy(a.clearValue.color.float32, rgba, sizeof(float) * 4);
    vkCmdClearAttachments(Vk_Cmd(), 1, &a, 1, &r);
}

void Vk_ClearDs(BOOL depth, float d, BOOL stencil, u32 s) {
    DX(Dx_ClearDs(depth, d, stencil, s))
    VkClearAttachment a;
    VkClearRect r = WholeRect();
    memset(&a, 0, sizeof a);
    a.aspectMask = (depth ? VK_IMAGE_ASPECT_DEPTH_BIT : 0) | (stencil ? VK_IMAGE_ASPECT_STENCIL_BIT : 0);
    a.clearValue.depthStencil.depth = d;
    a.clearValue.depthStencil.stencil = s;
    vkCmdClearAttachments(Vk_Cmd(), 1, &a, 1, &r);
}

VkTexBind Vk_Tex(const VkImg *im, VkSampler s) {
    VkTexBind t;
    BOOL depth = im->viewDepth != VK_NULL_HANDLE;
    t.view = depth ? im->viewDepth : im->view;
    t.sampler = s;
    t.layout = depth ? VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL : VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
    if (im->layout != t.layout) Port_Log("Vulkan: an image sampled in layout %d\n", (int)im->layout);
    return t;
}

void Vk_Bind(const VkPipe *p, VkSpan ubo, size_t uboSize, const VkTexBind *tex, int ntex) {
    DX(Dx_Bind(p, ubo, uboSize, tex, ntex))
    VkWriteDescriptorSet w[MAX_TEX + 1];
    VkDescriptorBufferInfo bi;
    VkDescriptorImageInfo ii[MAX_TEX];
    VkCommandBuffer cmd = Vk_Cmd();
    int n = 0, i;
    memset(w, 0, sizeof w);
    vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->pipe);
    if (uboSize) {
        bi.buffer = ubo.buf;
        bi.offset = ubo.off;
        bi.range = uboSize;
        w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[n].dstBinding = 0;
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
        w[n].pBufferInfo = &bi;
        n++;
    }
    for (i = 0; i < ntex && i < MAX_TEX; i++, n++) {
        ii[i].sampler = tex[i].sampler;
        ii[i].imageView = tex[i].view;
        ii[i].imageLayout = tex[i].layout;
        w[n].sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
        w[n].dstBinding = (u32)(i + 1);
        w[n].descriptorCount = 1;
        w[n].descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w[n].pImageInfo = &ii[i];
    }
    if (n) vkCmdPushDescriptorSetKHR(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, p->layout, 0, (u32)n, w);
}

void Vk_Stencil(u32 ref, u32 cmp) {
    VkCommandBuffer cmd;
    DX(Dx_Stencil(ref, cmp))
    cmd = Vk_Cmd();
    vkCmdSetStencilReference(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, ref);
    vkCmdSetStencilCompareMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, cmp);
    vkCmdSetStencilWriteMask(cmd, VK_STENCIL_FACE_FRONT_AND_BACK, 0xFF);
}

void Vk_Vertices(VkSpan a, size_t aBytes, const VkSpan *b, size_t bBytes) {
    VkBuffer bufs[2];
    VkDeviceSize offs[2];
    DX(Dx_Vertices(a, aBytes, b, bBytes))
    (void)aBytes;
    (void)bBytes;
    bufs[0] = a.buf;
    offs[0] = a.off;
    if (b) {
        bufs[1] = b->buf;
        offs[1] = b->off;
    }
    vkCmdBindVertexBuffers(Vk_Cmd(), 0, b ? 2 : 1, bufs, offs);
}

void Vk_Draw(u32 count, u32 first) {
    DX(Dx_Draw(count, first))
    vkCmdDraw(Vk_Cmd(), count, 1, first, 0);
}

BOOL Vk_InitD3d(void *sdlWindow, BOOL vsync) {
#ifdef RH_D3D
    if (S.ready) return FALSE;
    return Dx_Init(sdlWindow, vsync);
#else
    (void)sdlWindow;
    (void)vsync;
    return FALSE;
#endif
}

/* ==================================================================== */
/* The swapchain                                                        */
/* ==================================================================== */

static void SwapFree(BOOL chain) {
    int i;
    for (i = 0; i < MAX_SWAP; i++) {
        if (S.swapView[i]) vkDestroyImageView(gVk.dev, S.swapView[i], NULL);
        S.swapView[i] = VK_NULL_HANDLE;
    }
    if (chain && S.swap) {
        vkDestroySwapchainKHR(gVk.dev, S.swap, NULL);
        S.swap = VK_NULL_HANDLE;
    }
    gVk.nswap = 0;
}

static BOOL SwapMake(void) {
    VkSurfaceCapabilitiesKHR caps;
    VkSurfaceFormatKHR fmts[64];
    VkPresentModeKHR modes[16], mode = VK_PRESENT_MODE_FIFO_KHR;
    VkSwapchainCreateInfoKHR ci = { VK_STRUCTURE_TYPE_SWAPCHAIN_CREATE_INFO_KHR };
    VkSwapchainKHR old = S.swap;
    u32 n = 64, i, count;
    int pick = -1;
    vkDeviceWaitIdle(gVk.dev);
    S.swapDirty = FALSE;
    CHECK(vkGetPhysicalDeviceSurfaceCapabilitiesKHR(gVk.phys, S.surface, &caps), "surface");
    if (vkGetPhysicalDeviceSurfaceFormatsKHR(gVk.phys, S.surface, &n, fmts) < 0 || n == 0) return FALSE;
    for (i = 0; i < n; i++) {
        if (fmts[i].colorSpace != VK_COLOR_SPACE_SRGB_NONLINEAR_KHR) continue;
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM || (fmts[i].format == VK_FORMAT_R8G8B8A8_UNORM && pick < 0)) pick = (int)i;
        if (fmts[i].format == VK_FORMAT_B8G8R8A8_UNORM) break;
    }
    if (pick < 0) {
        Port_Log("Vulkan: no 8-bit surface format\n");
        return FALSE;
    }
    n = 16;
    vkGetPhysicalDeviceSurfacePresentModesKHR(gVk.phys, S.surface, &n, modes);
    if (!S.vsync) {
        for (i = 0; i < n; i++)
            if (modes[i] == VK_PRESENT_MODE_MAILBOX_KHR) mode = modes[i];
        for (i = 0; i < n; i++)
            if (modes[i] == VK_PRESENT_MODE_IMMEDIATE_KHR) mode = modes[i];
    }
    ci.imageExtent = caps.currentExtent;
    if (ci.imageExtent.width == 0xFFFFFFFFu) {
        int w = 0, h = 0;
        SDL_GetWindowSizeInPixels(S.window, &w, &h);
        ci.imageExtent.width = (u32)w;
        ci.imageExtent.height = (u32)h;
    }
    SwapFree(FALSE);
    if (ci.imageExtent.width == 0 || ci.imageExtent.height == 0) { /* minimized */
        if (old) vkDestroySwapchainKHR(gVk.dev, old, NULL);
        S.swap = VK_NULL_HANDLE;
        gVk.swapW = gVk.swapH = 0;
        return TRUE;
    }
    count = caps.minImageCount + 1 > 3 ? caps.minImageCount + 1 : 3;
    if (caps.maxImageCount && count > caps.maxImageCount) count = caps.maxImageCount;
    ci.surface = S.surface;
    ci.minImageCount = count;
    ci.imageFormat = fmts[pick].format;
    ci.imageColorSpace = fmts[pick].colorSpace;
    ci.imageArrayLayers = 1;
    ci.imageUsage = VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_TRANSFER_SRC_BIT;
    ci.imageSharingMode = VK_SHARING_MODE_EXCLUSIVE;
    ci.preTransform = caps.currentTransform;
    ci.compositeAlpha = VK_COMPOSITE_ALPHA_OPAQUE_BIT_KHR;
    ci.presentMode = mode;
    ci.clipped = VK_TRUE;
    ci.oldSwapchain = old;
    CHECK(vkCreateSwapchainKHR(gVk.dev, &ci, NULL, &S.swap), "swapchain");
    if (old) vkDestroySwapchainKHR(gVk.dev, old, NULL);
    n = MAX_SWAP;
    if (vkGetSwapchainImagesKHR(gVk.dev, S.swap, &n, S.swapImg) < 0) return FALSE;
    for (i = 0; i < n; i++)
        if (!View(&S.swapView[i], S.swapImg[i], ci.imageFormat, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1)) return FALSE;
    gVk.nswap = (int)n;
    gVk.swapFmt = ci.imageFormat;
    gVk.swapW = (int)ci.imageExtent.width;
    gVk.swapH = (int)ci.imageExtent.height;
    return TRUE;
}

void Vk_SetVsync(BOOL vsync) {
    DX(Dx_SetVsync(vsync))
    if (S.vsync == vsync) return;
    S.vsync = vsync;
    S.swapDirty = TRUE;
}

BOOL Vk_FrameBegin(void) {
    DXR(Dx_FrameBegin())
    int tries, w = 0, h = 0;
    Slot *s;
    if (!S.ready || S.inFrame) return FALSE;
    SDL_GetWindowSizeInPixels(S.window, &w, &h);
    if (w != gVk.swapW || h != gVk.swapH) S.swapDirty = TRUE;
    for (tries = 0; tries < 2; tries++) {
        VkResult r;
        if (S.swapDirty || !S.swap) {
            Vk_Flush(TRUE);
            if (!SwapMake() || !S.swap) {
                SDL_Delay(5);
                return FALSE;
            }
        }
        Vk_Cmd();
        s = &S.slot[S.cur];
        /* A fence too: waiting for the display here paces the frame, instead of in the middle
         * of it at the next Vk_Cmd. */
        r = vkAcquireNextImageKHR(gVk.dev, S.swap, UINT64_MAX, s->acq, S.acqFence, &S.imgIndex);
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            vkWaitForFences(gVk.dev, 1, &S.acqFence, VK_TRUE, UINT64_MAX);
            vkResetFences(gVk.dev, 1, &S.acqFence);
        }
        if (r == VK_SUCCESS || r == VK_SUBOPTIMAL_KHR) {
            S.acqSem = s->acq;
            S.acqWait = TRUE;
            break;
        }
        S.swapDirty = TRUE;
        if (r != VK_ERROR_OUT_OF_DATE_KHR || tries == 1) {
            if (r != VK_ERROR_OUT_OF_DATE_KHR) Port_Log("Vulkan: acquire: error %d\n", (int)r);
            return FALSE;
        }
    }
    Barrier(S.swapImg[S.imgIndex], VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_UNDEFINED,
            VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    BeginViews(S.swapView[S.imgIndex], VK_NULL_HANDLE, VK_NULL_HANDLE, gVk.swapW, gVk.swapH, TRUE);
    S.inFrame = TRUE;
    return TRUE;
}

const u8 *Vk_FrameRead(int *w, int *h, BOOL *bgr) {
    DXR(Dx_FrameRead(w, h, bgr))
    VkImage img = S.swapImg[S.imgIndex];
    if (!S.inFrame || !ReadReserve((VkDeviceSize)gVk.swapW * (VkDeviceSize)gVk.swapH * 4)) return NULL;
    Vk_End();
    Barrier(img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL);
    CopyOut(img, gVk.swapW, gVk.swapH);
    Barrier(img, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_TRANSFER_SRC_OPTIMAL, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL);
    Vk_Flush(TRUE);
    BeginViews(S.swapView[S.imgIndex], VK_NULL_HANDLE, VK_NULL_HANDLE, gVk.swapW, gVk.swapH, FALSE);
    *w = gVk.swapW;
    *h = gVk.swapH;
    *bgr = gVk.swapFmt == VK_FORMAT_B8G8R8A8_UNORM;
    return S.readPtr;
}

void Vk_FrameEnd(void) {
    DX(Dx_FrameEnd())
    VkPresentInfoKHR pi = { VK_STRUCTURE_TYPE_PRESENT_INFO_KHR };
    VkSemaphore done;
    VkResult r;
    if (!S.inFrame) return;
    Vk_End();
    Barrier(S.swapImg[S.imgIndex], VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL,
            VK_IMAGE_LAYOUT_PRESENT_SRC_KHR);
    done = S.slot[S.cur].done;
    Submit(done);
    pi.waitSemaphoreCount = 1;
    pi.pWaitSemaphores = &done;
    pi.swapchainCount = 1;
    pi.pSwapchains = &S.swap;
    pi.pImageIndices = &S.imgIndex;
    r = vkQueuePresentKHR(gVk.queue, &pi);
    if (r == VK_ERROR_OUT_OF_DATE_KHR || r == VK_SUBOPTIMAL_KHR) S.swapDirty = TRUE;
    else if (r != VK_SUCCESS) Port_Log("Vulkan: present: error %d\n", (int)r);
    S.inFrame = FALSE;
}

/* ==================================================================== */
/* Lifetime                                                             */
/* ==================================================================== */

static VKAPI_ATTR VkBool32 VKAPI_CALL DebugMsg(VkDebugUtilsMessageSeverityFlagBitsEXT sev, VkDebugUtilsMessageTypeFlagsEXT type,
                                               const VkDebugUtilsMessengerCallbackDataEXT *data, void *user) {
    (void)sev;
    (void)type;
    (void)user;
    fprintf(stderr, "VK: %s\n", data->pMessage);
    return VK_FALSE;
}

PFN_vkVoidFunction Vk_Loader(const char *name, void *user) {
    (void)user;
    return vkGetInstanceProcAddr(gVk.instance, name);
}

BOOL Vk_Ready(void) {
    DXR(Dx_Ready())
    return S.ready;
}

static BOOL HasExt(const VkExtensionProperties *e, u32 n, const char *name) {
    u32 i;
    for (i = 0; i < n; i++)
        if (strcmp(e[i].extensionName, name) == 0) return TRUE;
    return FALSE;
}

static BOOL MakeSurface(void) {
#ifdef _WIN32
    SDL_SysWMinfo wm;
    VkWin32SurfaceCreateInfoKHR ci = { VK_STRUCTURE_TYPE_WIN32_SURFACE_CREATE_INFO_KHR };
    SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(S.window, &wm) || wm.subsystem != SDL_SYSWM_WINDOWS) return FALSE;
    ci.hinstance = wm.info.win.hinstance;
    ci.hwnd = wm.info.win.window;
    CHECK(vkCreateWin32SurfaceKHR(gVk.instance, &ci, NULL, &S.surface), "surface");
    return TRUE;
#else
    return FALSE;
#endif
}

static BOOL MakeDevice(void) {
    VkPhysicalDevice devs[16];
    VkExtensionProperties *ext = NULL;
    VkPhysicalDeviceFeatures2 f2 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_FEATURES_2 };
    VkPhysicalDeviceVulkan11Features f11 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_1_FEATURES };
    VkPhysicalDeviceVulkan12Features f12 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_2_FEATURES };
    VkPhysicalDeviceVulkan13Features f13 = { VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_VULKAN_1_3_FEATURES };
    VkDeviceQueueCreateInfo qi = { VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO };
    VkDeviceCreateInfo di = { VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO };
    VkPhysicalDeviceProperties props;
    const char *exts[4];
    float prio = 1.0f;
    u32 n = 16, i, best = 0xFFFFFFFFu, bestFam = 0, next = 0;
    int bestScore = -1, nexts = 0;
    VkSampleCountFlags sc;
    if (vkEnumeratePhysicalDevices(gVk.instance, &n, devs) < 0 || n == 0) return FALSE;
    for (i = 0; i < n; i++) {
        VkQueueFamilyProperties qf[32];
        u32 nq = 32, q, ne = 0;
        int score;
        VkBool32 present = VK_FALSE;
        VkExtensionProperties *e;
        vkGetPhysicalDeviceProperties(devs[i], &props);
        if (props.apiVersion < VK_API_VERSION_1_3) continue;
        vkEnumerateDeviceExtensionProperties(devs[i], NULL, &ne, NULL);
        e = (VkExtensionProperties *)malloc(sizeof *e * (ne + 1));
        vkEnumerateDeviceExtensionProperties(devs[i], NULL, &ne, e);
        if (!HasExt(e, ne, VK_KHR_SWAPCHAIN_EXTENSION_NAME) || !HasExt(e, ne, VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME)) {
            free(e);
            continue;
        }
        vkGetPhysicalDeviceQueueFamilyProperties(devs[i], &nq, qf);
        for (q = 0; q < nq; q++) {
            vkGetPhysicalDeviceSurfaceSupportKHR(devs[i], q, S.surface, &present);
            if ((qf[q].queueFlags & VK_QUEUE_GRAPHICS_BIT) && present) break;
        }
        if (q == nq) {
            free(e);
            continue;
        }
        score = props.deviceType == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 3
                : props.deviceType == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 2 : 1;
        if (score > bestScore) {
            bestScore = score;
            best = i;
            bestFam = q;
            free(ext);
            ext = e;
            next = ne;
        } else {
            free(e);
        }
    }
    if (best == 0xFFFFFFFFu) {
        Port_Log("Vulkan: no graphics chip with Vulkan 1.3 and push descriptors\n");
        return FALSE;
    }
    gVk.phys = devs[best];
    gVk.family = bestFam;
    vkGetPhysicalDeviceProperties(gVk.phys, &props);
    vkGetPhysicalDeviceMemoryProperties(gVk.phys, &S.memProps);
    snprintf(gVk.name, sizeof gVk.name, "%s, Vulkan %u.%u.%u", props.deviceName, VK_API_VERSION_MAJOR(props.apiVersion),
             VK_API_VERSION_MINOR(props.apiVersion), VK_API_VERSION_PATCH(props.apiVersion));
    sc = props.limits.framebufferColorSampleCounts & props.limits.framebufferDepthSampleCounts &
         props.limits.framebufferStencilSampleCounts & props.limits.sampledImageColorSampleCounts;
    gVk.maxSamples = (sc & VK_SAMPLE_COUNT_8_BIT) ? 8 : (sc & VK_SAMPLE_COUNT_4_BIT) ? 4 : (sc & VK_SAMPLE_COUNT_2_BIT) ? 2 : 1;
    /* Enable every feature the chip has, because an upscaler's own passes may need them. */
    f2.pNext = &f11;
    f11.pNext = &f12;
    f12.pNext = &f13;
    vkGetPhysicalDeviceFeatures2(gVk.phys, &f2);
    f2.features.robustBufferAccess = VK_FALSE;
    if (!f13.dynamicRendering || !f2.features.independentBlend || !f2.features.fillModeNonSolid ||
        !f2.features.sampleRateShading) {
        Port_Log("Vulkan: %s lacks a feature the renderer needs\n", props.deviceName);
        free(ext);
        return FALSE;
    }
    exts[nexts++] = VK_KHR_SWAPCHAIN_EXTENSION_NAME;
    exts[nexts++] = VK_KHR_PUSH_DESCRIPTOR_EXTENSION_NAME;
    if (HasExt(ext, next, VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME)) exts[nexts++] = VK_KHR_DYNAMIC_RENDERING_EXTENSION_NAME;
    free(ext);
    qi.queueFamilyIndex = gVk.family;
    qi.queueCount = 1;
    qi.pQueuePriorities = &prio;
    di.pNext = &f2;
    di.queueCreateInfoCount = 1;
    di.pQueueCreateInfos = &qi;
    di.enabledExtensionCount = (u32)nexts;
    di.ppEnabledExtensionNames = exts;
    CHECK(vkCreateDevice(gVk.phys, &di, NULL, &gVk.dev), "device");
#define VK_API_LOAD(name) \
    name = (PFN_##name)vkGetDeviceProcAddr(gVk.dev, #name); \
    if (!name) { \
        Port_Log("Vulkan: no %s\n", #name); \
        return FALSE; \
    }
    VK_API_DEVICE(VK_API_LOAD)
#undef VK_API_LOAD
    vkGetDeviceQueue(gVk.dev, gVk.family, 0, &gVk.queue);
    return TRUE;
}

static BOOL MakeSampler(VkSampler *out, VkFilter f, VkSamplerAddressMode u, VkSamplerAddressMode v) {
    VkSamplerCreateInfo si = { VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO };
    si.magFilter = si.minFilter = f;
    si.mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST;
    si.addressModeU = u;
    si.addressModeV = v;
    si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
    si.maxLod = 0.0f;
    CHECK(vkCreateSampler(gVk.dev, &si, NULL, out), "sampler");
    return TRUE;
}

BOOL Vk_Init(void *sdlWindow, BOOL vsync) {
    static const VkSamplerAddressMode wraps[3] = { VK_SAMPLER_ADDRESS_MODE_REPEAT, VK_SAMPLER_ADDRESS_MODE_MIRRORED_REPEAT,
                                                   VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE };
    VkApplicationInfo app = { VK_STRUCTURE_TYPE_APPLICATION_INFO };
    VkInstanceCreateInfo ii = { VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO };
    VkCommandPoolCreateInfo pi = { VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO };
    VkCommandBufferAllocateInfo ai = { VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO };
    VkFenceCreateInfo fi = { VK_STRUCTURE_TYPE_FENCE_CREATE_INFO };
    VkSemaphoreCreateInfo si = { VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO };
    const char *iext[3];
    const char *layer = "VK_LAYER_KHRONOS_validation";
    BOOL debug = getenv("RH_VKDEBUG") != NULL;
    u32 version = VK_API_VERSION_1_0;
    int ni = 0, i;
    if (S.ready) return TRUE;
    memset(&S, 0, sizeof S);
    memset(&gVk, 0, sizeof gVk);
    S.window = (SDL_Window *)sdlWindow;
    S.vsync = vsync;
    if (SDL_Vulkan_LoadLibrary(NULL) != 0) {
        Port_Log("Vulkan: not installed here (%s)\n", SDL_GetError());
        return FALSE;
    }
    S.libLoaded = TRUE;
    vkGetInstanceProcAddr = (PFN_vkGetInstanceProcAddr)SDL_Vulkan_GetVkGetInstanceProcAddr();
    if (!vkGetInstanceProcAddr) goto fail;
    vkCreateInstance = (PFN_vkCreateInstance)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkCreateInstance");
    vkEnumerateInstanceVersion =
        (PFN_vkEnumerateInstanceVersion)vkGetInstanceProcAddr(VK_NULL_HANDLE, "vkEnumerateInstanceVersion");
    if (vkEnumerateInstanceVersion) vkEnumerateInstanceVersion(&version);
    if (!vkCreateInstance || version < VK_API_VERSION_1_3) {
        Port_Log("Vulkan: 1.3 is needed, this is %u.%u\n", VK_API_VERSION_MAJOR(version), VK_API_VERSION_MINOR(version));
        goto fail;
    }
    app.pApplicationName = "rh_pc";
    app.apiVersion = VK_API_VERSION_1_3;
    iext[ni++] = VK_KHR_SURFACE_EXTENSION_NAME;
#ifdef _WIN32
    iext[ni++] = VK_KHR_WIN32_SURFACE_EXTENSION_NAME;
#endif
    if (debug) iext[ni++] = VK_EXT_DEBUG_UTILS_EXTENSION_NAME;
    ii.pApplicationInfo = &app;
    ii.enabledExtensionCount = (u32)ni;
    ii.ppEnabledExtensionNames = iext;
    if (debug) {
        ii.enabledLayerCount = 1;
        ii.ppEnabledLayerNames = &layer;
    }
    if (vkCreateInstance(&ii, NULL, &gVk.instance) != VK_SUCCESS) {
        Port_Log("Vulkan: no instance\n");
        goto fail;
    }
#define VK_API_LOAD(name) \
    name = (PFN_##name)vkGetInstanceProcAddr(gVk.instance, #name); \
    if (!name) { \
        Port_Log("Vulkan: no %s\n", #name); \
        goto fail; \
    }
    VK_API_INSTANCE(VK_API_LOAD)
#undef VK_API_LOAD
    if (debug) {
        PFN_vkCreateDebugUtilsMessengerEXT mk =
            (PFN_vkCreateDebugUtilsMessengerEXT)vkGetInstanceProcAddr(gVk.instance, "vkCreateDebugUtilsMessengerEXT");
        VkDebugUtilsMessengerCreateInfoEXT mi = { VK_STRUCTURE_TYPE_DEBUG_UTILS_MESSENGER_CREATE_INFO_EXT };
        mi.messageSeverity = VK_DEBUG_UTILS_MESSAGE_SEVERITY_WARNING_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_SEVERITY_ERROR_BIT_EXT;
        mi.messageType = VK_DEBUG_UTILS_MESSAGE_TYPE_GENERAL_BIT_EXT | VK_DEBUG_UTILS_MESSAGE_TYPE_VALIDATION_BIT_EXT;
        mi.pfnUserCallback = DebugMsg;
        if (mk) mk(gVk.instance, &mi, NULL, &S.dbg);
    }
    if (!MakeSurface() || !MakeDevice()) goto fail;
    pi.flags = VK_COMMAND_POOL_CREATE_RESET_COMMAND_BUFFER_BIT;
    pi.queueFamilyIndex = gVk.family;
    if (vkCreateCommandPool(gVk.dev, &pi, NULL, &S.pool) != VK_SUCCESS) goto fail;
    ai.commandPool = S.pool;
    ai.level = VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    ai.commandBufferCount = 1;
    if (vkCreateFence(gVk.dev, &fi, NULL, &S.acqFence) != VK_SUCCESS) goto fail;
    for (i = 0; i < SLOTS; i++) {
        if (vkAllocateCommandBuffers(gVk.dev, &ai, &S.slot[i].cmd) != VK_SUCCESS ||
            vkCreateFence(gVk.dev, &fi, NULL, &S.slot[i].fence) != VK_SUCCESS ||
            vkCreateSemaphore(gVk.dev, &si, NULL, &S.slot[i].acq) != VK_SUCCESS ||
            vkCreateSemaphore(gVk.dev, &si, NULL, &S.slot[i].done) != VK_SUCCESS)
            goto fail;
    }
    if (!MakeSampler(&gVk.nearest, VK_FILTER_NEAREST, wraps[2], wraps[2]) ||
        !MakeSampler(&gVk.linear, VK_FILTER_LINEAR, wraps[2], wraps[2]))
        goto fail;
    for (i = 0; i < 9; i++)
        if (!MakeSampler(&gVk.wrap[i], VK_FILTER_LINEAR, wraps[i / 3], wraps[i % 3])) goto fail;
    if (!SwapMake()) goto fail;
    S.ready = TRUE;
    Port_Log("Vulkan: %s\n", gVk.name);
    return TRUE;
fail:
    Vk_Shutdown();
    return FALSE;
}

void Vk_Shutdown(void) {
    DX(Dx_Shutdown())
    int i, j;
    if (gVk.dev) {
        vkDeviceWaitIdle(gVk.dev);
        for (i = 0; i < SLOTS; i++) {
            Slot *s = &S.slot[i];
            DeferRun(&s->sub);
            DeferRun(&s->pend);
            free(s->sub.v);
            free(s->pend.v);
            for (j = 0; j < s->narena; j++) {
                vkDestroyBuffer(gVk.dev, s->arena[j].buf, NULL);
                vkFreeMemory(gVk.dev, s->arena[j].mem, NULL);
            }
            if (s->fence) vkDestroyFence(gVk.dev, s->fence, NULL);
            if (s->acq) vkDestroySemaphore(gVk.dev, s->acq, NULL);
            if (s->done) vkDestroySemaphore(gVk.dev, s->done, NULL);
        }
        if (S.acqFence) vkDestroyFence(gVk.dev, S.acqFence, NULL);
        for (i = 0; i < READ_BUFS; i++) {
            if (S.aBuf[i]) vkDestroyBuffer(gVk.dev, S.aBuf[i], NULL);
            if (S.aMem[i]) vkFreeMemory(gVk.dev, S.aMem[i], NULL);
        }
        if (S.readBuf) vkDestroyBuffer(gVk.dev, S.readBuf, NULL);
        if (S.readMem) vkFreeMemory(gVk.dev, S.readMem, NULL);
        SwapFree(TRUE);
        if (gVk.nearest) vkDestroySampler(gVk.dev, gVk.nearest, NULL);
        if (gVk.linear) vkDestroySampler(gVk.dev, gVk.linear, NULL);
        for (i = 0; i < 9; i++)
            if (gVk.wrap[i]) vkDestroySampler(gVk.dev, gVk.wrap[i], NULL);
        for (i = 0; i < 2; i++) {
            for (j = 0; j <= MAX_TEX; j++) {
                if (S.pipeLayout[i][j]) vkDestroyPipelineLayout(gVk.dev, S.pipeLayout[i][j], NULL);
                if (S.setLayout[i][j]) vkDestroyDescriptorSetLayout(gVk.dev, S.setLayout[i][j], NULL);
            }
        }
        while (S.chunks) {
            Chunk *c = S.chunks;
            S.chunks = c->next;
            vkFreeMemory(gVk.dev, c->mem, NULL);
            free(c->fr);
            free(c);
        }
        if (S.pool) vkDestroyCommandPool(gVk.dev, S.pool, NULL);
        vkDestroyDevice(gVk.dev, NULL);
    }
    if (gVk.instance) {
        if (S.surface) vkDestroySurfaceKHR(gVk.instance, S.surface, NULL);
        if (S.dbg) {
            PFN_vkDestroyDebugUtilsMessengerEXT rm =
                (PFN_vkDestroyDebugUtilsMessengerEXT)vkGetInstanceProcAddr(gVk.instance, "vkDestroyDebugUtilsMessengerEXT");
            if (rm) rm(gVk.instance, S.dbg, NULL);
        }
        vkDestroyInstance(gVk.instance, NULL);
    }
    if (S.libLoaded) SDL_Vulkan_UnloadLibrary();
    memset(&S, 0, sizeof S);
    memset(&gVk, 0, sizeof gVk);
}

#endif /* RH_VULKAN */
