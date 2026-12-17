/*
 * The Vulkan renderer (vk_gpu.h). Works like gl_gpu.c; read its notes first. The shaders are
 * gl_gpu.c's (tools/vk_shaders.py makes vk_spv.h from them), and the texture cache and batches are
 * shared (gpu_shared.c). Differences:
 *   - each draw gets a new uniform block from the frame's arena
 *   - depth test, blending, color masks and wireframe are part of a pipeline, made when first
 *     needed (PolyPipe)
 *   - a list's textures are uploaded before its pass begins, since an upload cannot be recorded
 *     inside one
 *   - the multisampled passes shade each sample (gl_SampleID) in one draw
 *
 * FSR 3 / 4 (vk_fsr.h; PortConfig.fsr with fsrVersion 0): every picture comes from render3d_ip
 * (hw.h, hw_motion), drawn smaller and shifted by a fraction of a pixel (uJitter). A second pass
 * (polymv) writes where each pixel was in the previous picture and marks blended polygons. The
 * upscaler does not carry alpha and coverage, so the merge pass takes them from the small picture.
 * MSAA and FXAA are off. Lists with only 2D use FSR 1.
 */
#ifdef RH_VULKAN

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_shared.h"
#include "hw.h"
#include "port/log.h"
#include "port/platform.h"
#include "port/port.h"
#include "vk_core.h"
#include "vk_fsr.h"
#include "vk_gpu.h"
#include "vk_spv.h"

#define SCR_W 256
#define SCR_H 192
#define MAX_SCALE 8

/* POLYGON_ATTR and DISP3DCNT bits, rendering registers (gl_gpu.c) */
#define PA_TRANS_DEPTH (1u << 11)
#define PA_DEPTH_EQUAL (1u << 14)
#define PA_FOG (1u << 15)
#define D3_TEXTURE (1u << 0)
#define D3_HIGHLIGHT (1u << 1)
#define D3_ALPHA_TEST (1u << 2)
#define D3_BLEND (1u << 3)
#define D3_EDGE (1u << 5)
#define D3_FOG_ALPHA (1u << 6)
#define D3_FOG (1u << 7)
#define D3_CLEAR_IMAGE (1u << 14)
#define RR_EDGE_COLOR 0x10
#define RR_ALPHA_REF 0x20
#define RR_CLEAR_COLOR 0x30
#define RR_CLEAR_DEPTH 0x34
#define RR_CLRIMAGE_OFS 0x36
#define RR_FOG_COLOR 0x38
#define RR_FOG_OFFSET 0x3C
#define RR_FOG_TABLE 0x40
#define RR_TOON_TABLE 0x60

#define F_COLOR VK_FORMAT_R8G8B8A8_UNORM
#define F_COV VK_FORMAT_R8_UNORM
#define F_DEPTH VK_FORMAT_D32_SFLOAT_S8_UINT
#define U_TARGET (VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT)
#define U_XFER (VK_IMAGE_USAGE_TRANSFER_SRC_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)
#define READ VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL

/* A frame target, or with samples > 1 the multisampled one that MSAA draws the lists into */
typedef struct Target {
    VkImg color[2]; /* color[cur] is the picture, the other one the post pass's output */
    int cur;
    VkImg attr, depth;
    VkImg cov[2];
    BOOL covValid;
    int samples;
    int W, H, baseW, baseH, S;
    u32 serial, tv;
    BOOL valid;
    VkImg up[2], upCov; /* FSR: the picture scaled up to upS */
    int upW, upH, upS;
    BOOL upValid;
    /* FSR 3 / 4: where each pixel was, how little its history counts, the upscaler's picture */
    VkImg mv, react, fsrOut;
    BOOL motion;        /* this picture is being drawn with those */
} Target;

/* The key of a polygon pipeline: log2 of the samples (2 bits), then these */
#define PP_DEPTH_EQUAL 4
#define PP_WIRE 8
#define PP_BLEND 16
#define PP_DEPTH_WRITE 32
#define PP_STENCIL_NE 64  /* draw where the stencil is not the reference; else everywhere */
#define PP_ATTR_SHIFT 7   /* attachment 1's mask: 0 all, 1 green and blue, 2 blue */
#define PP_COUNT 512

static struct {
    BOOL ready, on;
    int api;            /* 1 Vulkan, 2 Direct3D (vk_core.h, gVk.d3d) */
    int scale, filter, msaa, fsr;
    BOOL fxaa;
    Target ms, tgt[2], ip;
    BOOL ipOn;
    int readW, readH; /* the size of the 3D picture last read back (Read3d) */
    VkImg clearImg, dummy;
    VkImg rec[3], out[3];
    VkPipe poly[PP_COUNT];
    VkPipe clearA[4], clearB[4], stencil[4], post[4];
    VkPipe resolve, fxaaP, easu, rcas, compose;
    /* FSR 3 / 4 */
    int fsrVersion;
    BOOL temporal;      /* asked for and available */
    BOOL tFailed;       /* AMD's libraries failed: FSR 1 from then on */
    BOOL tLive;         /* the previous picture went through it, so it has a history */
    float jit[2];       /* this picture's offset in image pixels */
    u64 tLastNs;
    VkPipe polyMv[4], merge;
} V;

static u32 Rr32(const u32 *rr, u32 ofs) { return rr[ofs >> 2]; }
static u32 Rr16(const u32 *rr, u32 ofs) { return (rr[ofs >> 2] >> ((ofs & 2) * 8)) & 0xFFFF; }
static u32 Rr8(const u32 *rr, u32 ofs) { return (rr[ofs >> 2] >> ((ofs & 3) * 8)) & 0xFF; }
static int Exp6(int c5) { return c5 ? (c5 << 1) | 1 : 0; }
static u32 ExpandDepth(u32 v) {
    v &= 0x7FFF;
    return v * 0x200 + ((v + 1) >> 15) * 0x1FF;
}
static int Log2(int n) { return n >= 8 ? 3 : n >= 4 ? 2 : n >= 2 ? 1 : 0; }

/* ==================================================================== */
/* Pipelines                                                            */
/* ==================================================================== */

#define SPV(name) kSpv_##name, sizeof kSpv_##name

/* A full-screen pass's pipeline, created on first use. mode: 0 colour only, 1 the rear plane
 * (colour, attributes and depth), 2 the stencil alone. */
static VkPipe *QuadPipe(VkPipe *p, const u32 *fs, size_t fsBytes, int nSamplers, BOOL ubo, int nColor, VkFormat c1, BOOL ds,
                        int samples, int mode) {
    VkPipeDesc d;
    if (p->pipe) return p;
    memset(&d, 0, sizeof d);
    d.vs = kSpv_post_vs; /* the vertex shader of every full-screen pass */
    d.vsBytes = sizeof kSpv_post_vs;
    d.fs = fs;
    d.fsBytes = fsBytes;
    d.nSamplers = nSamplers;
    d.ubo = ubo;
    d.nColor = nColor;
    d.color[0] = F_COLOR;
    d.color[1] = c1;
    d.depth = ds ? F_DEPTH : VK_FORMAT_UNDEFINED;
    d.samples = samples;
    d.mask[0] = d.mask[1] = 0xF;
    d.depthOp = VK_COMPARE_OP_ALWAYS;
    d.stencilOp = VK_COMPARE_OP_ALWAYS;
    if (mode == 1) {
        d.depthTest = d.depthWrite = TRUE;
    } else if (mode == 2) {
        d.mask[0] = d.mask[1] = 0;
        d.stencil = TRUE;
    }
    if (!Vk_Pipe(p, &d)) Port_Log("Vulkan: a pass's pipeline was not made\n");
    return p;
}

static VkPipe *PolyPipe(int key) {
    static const u8 kAttrMask[3] = { 0xF, VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT, VK_COLOR_COMPONENT_B_BIT };
    VkPipe *p = &V.poly[key];
    VkPipeDesc d;
    if (p->pipe) return p;
    memset(&d, 0, sizeof d);
    d.vs = kSpv_poly_vs;
    d.vsBytes = sizeof kSpv_poly_vs;
    d.fs = kSpv_poly_fs;
    d.fsBytes = sizeof kSpv_poly_fs;
    d.nSamplers = 1;
    d.ubo = TRUE;
    d.nColor = 2;
    d.color[0] = d.color[1] = F_COLOR;
    d.depth = F_DEPTH;
    d.samples = 1 << (key & 3);
    d.blend0 = (key & PP_BLEND) ? 1 : 0;
    d.mask[0] = 0xF;
    d.mask[1] = kAttrMask[(key >> PP_ATTR_SHIFT) & 3];
    d.depthTest = TRUE;
    d.depthWrite = (key & PP_DEPTH_WRITE) != 0;
    d.depthOp = (key & PP_DEPTH_EQUAL) ? VK_COMPARE_OP_LESS_OR_EQUAL : VK_COMPARE_OP_LESS;
    d.stencil = TRUE;
    d.stencilOp = (key & PP_STENCIL_NE) ? VK_COMPARE_OP_NOT_EQUAL : VK_COMPARE_OP_ALWAYS;
    d.wire = (key & PP_WIRE) != 0;
    d.polyVtx = TRUE;
    if (!Vk_Pipe(p, &d)) Port_Log("Vulkan: a polygon pipeline was not made\n");
    return p;
}

/* ==================================================================== */
/* Frame targets                                                        */
/* ==================================================================== */

static void TargetFree(Target *t) {
    int i;
    for (i = 0; i < 2; i++) {
        Vk_ImgFree(&t->color[i]);
        Vk_ImgFree(&t->cov[i]);
        Vk_ImgFree(&t->up[i]);
    }
    Vk_ImgFree(&t->attr);
    Vk_ImgFree(&t->depth);
    Vk_ImgFree(&t->upCov);
    Vk_ImgFree(&t->mv);
    Vk_ImgFree(&t->react);
    Vk_ImgFree(&t->fsrOut);
    memset(t, 0, sizeof *t);
}

/* Sizes target t for a frame of w x h at scale s with n samples (1: a frame target). */
static BOOL TargetSize(Target *t, int w, int h, int s, int n) {
    BOOL ok;
    if (t->color[0].img && t->W == w * s && t->H == h * s && t->samples == n) {
        t->baseW = w;
        t->baseH = h;
        t->S = s;
        return TRUE;
    }
    TargetFree(t);
    t->baseW = w;
    t->baseH = h;
    t->S = s;
    t->W = w * s;
    t->H = h * s;
    t->samples = n;
    ok = Vk_ImgCreate(&t->color[0], F_COLOR, t->W, t->H, 1, n, U_TARGET | (n > 1 ? 0 : U_XFER)) &&
         Vk_ImgCreate(&t->color[1], F_COLOR, t->W, t->H, 1, n, U_TARGET | (n > 1 ? 0 : U_XFER)) &&
         Vk_ImgCreate(&t->attr, F_COLOR, t->W, t->H, 1, n, U_TARGET) &&
         Vk_ImgCreate(&t->depth, F_DEPTH, t->W, t->H, 1, n, VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT | VK_IMAGE_USAGE_SAMPLED_BIT);
    if (ok && n == 1)
        ok = Vk_ImgCreate(&t->cov[0], F_COV, t->W, t->H, 1, 1, U_TARGET) && Vk_ImgCreate(&t->cov[1], F_COV, t->W, t->H, 1, 1, U_TARGET);
    if (!ok) {
        Port_Log("Vulkan: no 3D frame target of %d x %d\n", t->W, t->H);
        TargetFree(t);
        return FALSE;
    }
    return TRUE;
}

/* ==================================================================== */
/* Drawing a list                                                       */
/* ==================================================================== */

/* Brings the batches' textures up to date before the pass begins: uploads cannot go inside it. */
static const GpuTex **sBatchTex;
static int sBatchTexCap;

static void ListTextures(const HwAccel3d *f, int nb) {
    int i;
    if (nb > sBatchTexCap) {
        sBatchTexCap = nb + 256;
        sBatchTex = (const GpuTex **)realloc((void *)sBatchTex, sizeof(*sBatchTex) * (size_t)sBatchTexCap);
    }
    for (i = 0; i < nb; i++) {
        const GpuBatch *b = &gGpuBatch[i];
        BOOL textured = (f->disp3dcnt & D3_TEXTURE) && ((b->tex >> 26) & 7) != 0;
        sBatchTex[i] = textured ? GpuTex_Get(b->tex, b->pltt) : NULL;
    }
}

static void PolyUniforms(VkU_poly *u, const HwAccel3d *f, const GpuBatch *b, const Target *t, BOOL wbuf) {
    int fmt = (int)((b->tex >> 26) & 7), i;
    BOOL textured = (f->disp3dcnt & D3_TEXTURE) && fmt != 0;
    int alpha = (int)((b->attr >> 16) & 31);
    if (alpha == 0) alpha = 31; /* wireframe */
    memset(u, 0, sizeof *u);
    u->uSize[0] = (float)t->W;
    u->uSize[1] = (float)t->H;
    if (t->motion) { /* image rows run upward, the frame's y down */
        u->uJitter[0] = V.jit[0];
        u->uJitter[1] = -V.jit[1];
    }
    u->uAlphaRef = (f->disp3dcnt & D3_ALPHA_TEST) ? (float)(Rr8(f->rregs, RR_ALPHA_REF) & 31) : -1.0f;
    u->uHighlight = (f->disp3dcnt & D3_HIGHLIGHT) != 0;
    for (i = 0; i < 32; i++) {
        u32 c = Rr16(f->rregs, RR_TOON_TABLE + (u32)i * 2);
        u->uToon[i][0] = (float)Exp6((int)(c & 31));
        u->uToon[i][1] = (float)Exp6((int)((c >> 5) & 31));
        u->uToon[i][2] = (float)Exp6((int)((c >> 10) & 31));
    }
    u->uTexFmt = textured ? fmt : 0;
    u->uMode = (int)((b->attr >> 4) & 3);
    u->uPolyAlpha = (float)alpha;
    u->uWbuf = wbuf;
    u->uDepthBias = (b->attr & PA_DEPTH_EQUAL) ? (wbuf ? 255.0f : 512.0f) : 0.0f;
    if (textured) {
        int repS = (b->tex >> 16) & 1, repT = (b->tex >> 17) & 1;
        u->uTexSize[0] = 8 << ((b->tex >> 20) & 7);
        u->uTexSize[1] = 8 << ((b->tex >> 23) & 7);
        u->uWrap[0] = repS;
        u->uWrap[1] = repT;
        u->uWrap[2] = (b->tex >> 18) & 1;
        u->uWrap[3] = (b->tex >> 19) & 1;
        u->uFilter = V.filter == PORT_TEXFILTER_ALL || (V.filter == PORT_TEXFILTER_WORLD && (repS || repT));
    }
}

/* Draws a batch with pipeline `key`, and its uniforms with `pass` and the attributes filled in. */
static void DrawPoly(const VkU_poly *base, const GpuBatch *b, const GpuTex *tex, int key, int pass, const float attr[4]) {
    VkSpan sp = Vk_Arena(sizeof *base);
    VkU_poly *u = (VkU_poly *)sp.ptr;
    VkTexBind tb;
    VkPipe *p = PolyPipe(key);
    const VkImg *im = tex && tex->tex ? (const VkImg *)(uintptr_t)tex->tex : &V.dummy;
    if (!u || !p->pipe) return;
    *u = *base;
    u->uPass = pass;
    memcpy(u->uAttr, attr, sizeof u->uAttr);
    tb.view = im->view;
    tb.sampler = gVk.nearest; /* the shader does its own filtering */
    tb.layout = READ;
    Vk_Bind(p, sp, sizeof *u, &tb, 1);
    Vk_Draw((u32)b->count, (u32)b->first);
}

static void DrawBatch(const HwAccel3d *f, const GpuBatch *b, const GpuTex *tex, const Target *t, BOOL wbuf) {
    static const float kNone[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
    u32 id = (b->attr >> 24) & 63;
    BOOL fog = (b->attr & PA_FOG) != 0;
    int alpha = (int)((b->attr >> 16) & 31);
    int key = Log2(t->samples) | ((b->attr & PA_DEPTH_EQUAL) ? PP_DEPTH_EQUAL : 0) | (b->wire ? PP_WIRE : 0);
    int opaque = key | PP_DEPTH_WRITE, trans;
    float oattr[4];
    VkU_poly u;
    PolyUniforms(&u, f, b, t, wbuf);
    /* attr and depth are written whole, as for an opaque pixel */
    oattr[0] = (float)id / 63.0f;
    oattr[1] = fog ? 1.0f : 0.0f;
    oattr[2] = 1.0f;
    oattr[3] = 0.0f;
    if (!b->trans) {
        Vk_Stencil(0x80, 0xFF);
        DrawPoly(&u, b, tex, opaque, 2, oattr);
        return;
    }
    if (alpha == 31 || alpha == 0) {
        /* the fragments of alpha 31 (from a texture with alpha) are drawn as opaque */
        Vk_Stencil(0x80, 0xFF);
        DrawPoly(&u, b, tex, opaque, 0, oattr);
    }
    /* attr: keep the opaque ID, clear the edge flag, and the fog flag unless this polygon has it
     * too */
    trans = key | PP_STENCIL_NE | ((fog ? 2 : 1) << PP_ATTR_SHIFT) | ((b->attr & PA_TRANS_DEPTH) ? PP_DEPTH_WRITE : 0);
    if (f->disp3dcnt & D3_BLEND) {
        /* replace the colour of pixels without alpha */
        Vk_Stencil(0xC0 | id, 0x80);
        DrawPoly(&u, b, tex, trans, 1, kNone);
        /* blend over the others, except those of this ID; the larger alpha stays */
        Vk_Stencil(0xC0 | id, 0xFF);
        DrawPoly(&u, b, tex, trans | PP_BLEND, 1, kNone);
    } else {
        Vk_Stencil(0xC0 | id, 0xFF);
        DrawPoly(&u, b, tex, trans, 1, kNone);
    }
}

/* FSR 3 / 4: the motion pass's pipelines. Key bit 0 is wireframe; bit 1 writes only the reactive
 * mask and no motion. */
static VkPipe *MvPipe(int key) {
    VkPipe *p = &V.polyMv[key];
    VkPipeDesc d;
    if (p->pipe) return p;
    memset(&d, 0, sizeof d);
    d.vs = kSpv_polymv_vs;
    d.vsBytes = sizeof kSpv_polymv_vs;
    d.fs = kSpv_polymv_fs;
    d.fsBytes = sizeof kSpv_polymv_fs;
    d.nSamplers = 1;
    d.ubo = TRUE;
    d.nColor = 2;
    d.color[0] = VK_FORMAT_R16G16_SFLOAT;
    d.color[1] = F_COV;
    d.depth = F_DEPTH;
    d.samples = 1;
    d.mask[0] = (key & 2) ? 0 : 0xF;
    d.mask[1] = 0xF;
    d.depthTest = TRUE;
    d.depthOp = VK_COMPARE_OP_LESS_OR_EQUAL;
    d.stencilOp = VK_COMPARE_OP_ALWAYS;
    d.wire = (key & 1) != 0;
    d.polyVtx = 2;
    if (!Vk_Pipe(p, &d)) Port_Log("Vulkan: a motion pipeline was not made\n");
    return p;
}

static void DrawMv(const VkU_poly *base, const GpuBatch *b, const GpuTex *tex, int key, int pass, float react) {
    VkSpan sp = Vk_Arena(sizeof *base);
    VkU_poly *u = (VkU_poly *)sp.ptr;
    VkTexBind tb;
    VkPipe *p = MvPipe(key);
    const VkImg *im = tex && tex->tex ? (const VkImg *)(uintptr_t)tex->tex : &V.dummy;
    if (!u || !p->pipe) return;
    *u = *base;
    u->uPass = pass;
    u->uAttr[0] = react;
    tb.view = im->view;
    tb.sampler = gVk.nearest;
    tb.layout = READ;
    Vk_Bind(p, sp, sizeof *u, &tb, 1);
    Vk_Draw((u32)b->count, (u32)b->first);
}

/* Draws a batch in the motion pass. Its motion goes where its depth is the one in the depth buffer.
 * Where it was blended it also raises the reactive mask, so the upscaler relies less on its
 * history. */
static void MotionBatch(const HwAccel3d *f, const GpuBatch *b, const GpuTex *tex, const Target *t, BOOL wbuf) {
    int alpha = (int)((b->attr >> 16) & 31), key = b->wire ? 1 : 0;
    VkU_poly u;
    PolyUniforms(&u, f, b, t, wbuf);
    if (!b->trans) {
        DrawMv(&u, b, tex, key, 2, 0.0f);
        return;
    }
    if (alpha == 31 || alpha == 0) DrawMv(&u, b, tex, key, 0, 0.0f);
    DrawMv(&u, b, tex, key | ((b->attr & PA_TRANS_DEPTH) ? 0 : 2), 1, 0.5f);
}

/* Uploads the rear plane's bitmap from VRAM, for DrawList. */
static BOOL ClearImage(void) {
    static u16 img[256 * 256 * 2];
    static u8 raw[0x20000 * 2];
    int i;
    GpuTex_Read(0, 0x40000, 0x20000, raw);
    GpuTex_Read(0, 0x60000, 0x20000, raw + 0x20000);
    for (i = 0; i < 256 * 256; i++) {
        img[i * 2] = (u16)(raw[i * 2] | (raw[i * 2 + 1] << 8));
        img[i * 2 + 1] = (u16)(raw[0x20000 + i * 2] | (raw[0x20000 + i * 2 + 1] << 8));
    }
    if (!V.clearImg.img &&
        !Vk_ImgCreate(&V.clearImg, VK_FORMAT_R16G16_UINT, 256, 256, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
        return FALSE;
    Vk_ImgUpload(&V.clearImg, img, sizeof img);
    return TRUE;
}

/* Draws a list: clears the target for it (gpu3d.c, clear_rows), draws its polygons, then edge
 * marking and fog. */
static void DrawList(const HwAccel3d *f, const HwAccelList *l, Target *t, BOOL first) {
    u32 cc = Rr32(f->rregs, RR_CLEAR_COLOR);
    float cd = (float)ExpandDepth(Rr16(f->rregs, RR_CLEAR_DEPTH)) / 16777216.0f;
    float attr[4], col[4];
    int ca = (int)((cc >> 16) & 31), si = Log2(t->samples), nv = 0, nb = 0, i;
    BOOL wbuf = l ? (l->swapParam & 2) != 0 : FALSE;
    BOOL keep = l && l->keepColor, image = !keep && (f->disp3dcnt & D3_CLEAR_IMAGE) != 0;
    VkSpan vtx, prev;

    memset(&vtx, 0, sizeof vtx);
    memset(&prev, 0, sizeof prev);
    if (l) GpuBatch_Build(f, l, t->S, &nv, &nb);
    if (nv) {
        ListTextures(f, nb);
        vtx = Vk_Arena((VkDeviceSize)nv * sizeof(GpuVtx));
        if (!vtx.ptr) nv = 0;
        else memcpy(vtx.ptr, gGpuVtx, (size_t)nv * sizeof(GpuVtx));
    }
    if (nv && t->motion) {
        prev = Vk_Arena((VkDeviceSize)nv * sizeof(float) * 2);
        if (prev.ptr) memcpy(prev.ptr, gGpuPrev, (size_t)nv * sizeof(float) * 2);
    }
    if (image && !ClearImage()) image = FALSE;

    attr[0] = (float)((cc >> 24) & 63) / 63.0f;
    attr[1] = (cc & 0x8000) ? 1.0f : 0.0f;
    attr[2] = attr[3] = 0.0f;
    Vk_Begin(&t->color[t->cur], 0, &t->attr, &t->depth, t->W, t->H);
    Vk_ClearColor(1, attr);
    Vk_ClearDs(TRUE, cd, TRUE, 0);
    if (keep) {
        /* set stencil bit 7 where the kept colours have alpha */
        VkPipe *p = QuadPipe(&V.stencil[si], t->samples > 1 ? kSpv_stencil_ms_fs : kSpv_stencil_fs,
                             t->samples > 1 ? sizeof kSpv_stencil_ms_fs : sizeof kSpv_stencil_fs, 1, FALSE, 0, F_COLOR, TRUE,
                             t->samples, 2);
        VkSpan none;
        VkTexBind tb;
        memset(&none, 0, sizeof none);
        Vk_End();
        Vk_ImgTo(&t->color[t->cur], READ);
        Vk_Begin(NULL, 0, NULL, &t->depth, t->W, t->H);
        tb = Vk_Tex(&t->color[t->cur], gVk.nearest);
        Vk_Bind(p, none, 0, &tb, 1);
        Vk_Stencil(0x80, 0xFF);
        Vk_Draw(4, 0);
        Vk_End();
        Vk_Begin(&t->color[t->cur], 0, &t->attr, &t->depth, t->W, t->H);
    } else if (image) {
        u32 ofs = Rr16(f->rregs, RR_CLRIMAGE_OFS);
        VkTexBind tb = Vk_Tex(&V.clearImg, gVk.nearest);
        int pass;
        for (pass = 0; pass < 2; pass++) {
            VkPipe *p = QuadPipe(pass ? &V.clearB[si] : &V.clearA[si], SPV(clearimg_fs), 1, TRUE, 2, F_COLOR, TRUE, t->samples,
                                 pass ? 2 : 1);
            VkSpan sp = Vk_Arena(sizeof(VkU_clearimg));
            VkU_clearimg *u = (VkU_clearimg *)sp.ptr;
            if (!u) break;
            memset(u, 0, sizeof *u);
            u->uOfs[0] = (int)(ofs & 0xFF);
            u->uOfs[1] = (int)((ofs >> 8) & 0xFF);
            u->uS = t->S;
            u->uH = t->H;
            u->uOrigin[0] = f->tv ? HW_TV_ORIGIN_X + HW_TV_SIDE(f->tv) : 0;
            u->uOrigin[1] = f->tv ? HW_TV_ORIGIN_Y : 0;
            u->uStencilPass = pass;
            Vk_Bind(p, sp, sizeof *u, &tb, 1);
            Vk_Stencil(0x80, 0xFF);
            Vk_Draw(4, 0);
        }
    } else {
        col[0] = (float)Exp6((int)(cc & 31)) / 63.0f;
        col[1] = (float)Exp6((int)((cc >> 5) & 31)) / 63.0f;
        col[2] = (float)Exp6((int)((cc >> 10) & 31)) / 63.0f;
        col[3] = ca ? (float)(ca + 1) / 32.0f : 0.0f;
        Vk_ClearColor(0, col);
        if (ca) Vk_ClearDs(FALSE, 0.0f, TRUE, 0x80);
    }
    if (nv) {
        Vk_Vertices(vtx, (size_t)nv * sizeof(GpuVtx), NULL, 0);
        for (i = 0; i < nb; i++) DrawBatch(f, &gGpuBatch[i], sBatchTex[i], t, wbuf);
    }
    Vk_End();
    if (t->motion) {
        static const float kZero[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
        Vk_Begin(&t->mv, 0, &t->react, &t->depth, t->W, t->H);
        if (first) {
            Vk_ClearColor(0, kZero);
            Vk_ClearColor(1, kZero);
        }
        if (nv && prev.ptr) {
            Vk_Vertices(vtx, (size_t)nv * sizeof(GpuVtx), &prev, (size_t)nv * sizeof(float) * 2);
            for (i = 0; i < nb; i++) MotionBatch(f, &gGpuBatch[i], sBatchTex[i], t, wbuf);
        }
        Vk_End();
    }

    /* edge marking and fog (gpu3d.c, finish_band) */
    if (f->disp3dcnt & (D3_EDGE | D3_FOG)) {
        const u32 *rr = f->rregs;
        VkPipe *p = QuadPipe(&V.post[si], t->samples > 1 ? kSpv_post_ms_fs : kSpv_post_fs,
                             t->samples > 1 ? sizeof kSpv_post_ms_fs : sizeof kSpv_post_fs, 3, TRUE, 1, F_COLOR, FALSE, t->samples, 0);
        VkSpan sp = Vk_Arena(sizeof(VkU_post));
        VkU_post *u = (VkU_post *)sp.ptr;
        VkTexBind tb[3];
        u32 fc = Rr32(rr, RR_FOG_COLOR);
        if (!u) return;
        memset(u, 0, sizeof *u);
        u->uSize[0] = t->W;
        u->uSize[1] = t->H;
        u->uEdge = (f->disp3dcnt & D3_EDGE) != 0;
        u->uFog = (f->disp3dcnt & D3_FOG) != 0;
        u->uS = t->S;
        for (i = 0; i < 8; i++) {
            u32 c = Rr16(rr, RR_EDGE_COLOR + (u32)i * 2);
            u->uEdgeColor[i][0] = (float)Exp6((int)(c & 31));
            u->uEdgeColor[i][1] = (float)Exp6((int)((c >> 5) & 31));
            u->uEdgeColor[i][2] = (float)Exp6((int)((c >> 10) & 31));
        }
        u->uClearId = (int)((cc >> 24) & 63);
        u->uClearZ = (float)ExpandDepth(Rr16(rr, RR_CLEAR_DEPTH));
        u->uFogColor[0] = (float)Exp6((int)(fc & 31));
        u->uFogColor[1] = (float)Exp6((int)((fc >> 5) & 31));
        u->uFogColor[2] = (float)Exp6((int)((fc >> 10) & 31));
        u->uFogColor[3] = (float)((fc >> 16) & 31);
        u->uFogOfs = (int)((Rr16(rr, RR_FOG_OFFSET) & 0x7FFF) * 0x200);
        u->uFogShift = (int)((f->disp3dcnt >> 8) & 15);
        u->uFogAlphaOnly = (f->disp3dcnt & D3_FOG_ALPHA) != 0;
        for (i = 0; i < 32; i++) u->uFogTable[i + 1][0] = (int)(Rr8(rr, RR_FOG_TABLE + (u32)i) & 0x7F);
        u->uFogTable[0][0] = u->uFogTable[1][0];
        u->uFogTable[33][0] = u->uFogTable[32][0];
        Vk_ImgTo(&t->color[t->cur], READ);
        Vk_ImgTo(&t->attr, READ);
        Vk_ImgTo(&t->depth, VK_IMAGE_LAYOUT_DEPTH_STENCIL_READ_ONLY_OPTIMAL);
        tb[0] = Vk_Tex(&t->color[t->cur], gVk.nearest);
        tb[1] = Vk_Tex(&t->attr, gVk.nearest);
        tb[2] = Vk_Tex(&t->depth, gVk.nearest);
        Vk_Begin(&t->color[t->cur ^ 1], 0, NULL, NULL, t->W, t->H);
        Vk_Bind(p, sp, sizeof *u, tb, 3);
        Vk_Draw(4, 0);
        Vk_End();
        t->cur ^= 1;
    }
}

/* MSAA's sample count for a target of w x h (gl_gpu.c, MsSamples) */
static int MsSamples(int w, int h) {
    int n = V.msaa;
    if (n > gVk.maxSamples) n = gVk.maxSamples;
    while (n > 1 && (double)w * h * n > 8e6) n /= 2;
    return n >= 8 ? 8 : n >= 4 ? 4 : n >= 2 ? 2 : 1;
}

/* MSAA: resolves ms into frame target t, with its coverage. */
static void Resolve(Target *t, Target *ms) {
    VkPipe *p = QuadPipe(&V.resolve, SPV(resolve_fs), 1, TRUE, 2, F_COV, FALSE, 1, 0);
    VkSpan sp = Vk_Arena(sizeof(VkU_resolve));
    VkU_resolve *u = (VkU_resolve *)sp.ptr;
    VkTexBind tb;
    if (!u) return;
    memset(u, 0, sizeof *u);
    u->uN = ms->samples;
    Vk_ImgTo(&ms->color[ms->cur], READ);
    tb = Vk_Tex(&ms->color[ms->cur], gVk.nearest);
    Vk_Begin(&t->color[t->cur], 0, &t->cov[t->cur], NULL, t->W, t->H);
    Vk_Bind(p, sp, sizeof *u, &tb, 1);
    Vk_Draw(4, 0);
    Vk_End();
    t->covValid = TRUE;
}

/* FXAA over frame target t's picture, into its other colour and coverage images */
static void Fxaa(Target *t) {
    VkPipe *p = QuadPipe(&V.fxaaP, SPV(fxaa_fs), 2, TRUE, 2, F_COV, FALSE, 1, 0);
    VkSpan sp = Vk_Arena(sizeof(VkU_fxaa));
    VkU_fxaa *u = (VkU_fxaa *)sp.ptr;
    VkTexBind tb[2];
    if (!u) return;
    memset(u, 0, sizeof *u);
    u->uHaveCov = t->covValid;
    u->uSize[0] = t->W;
    u->uSize[1] = t->H;
    Vk_ImgTo(&t->color[t->cur], READ);
    Vk_ImgTo(&t->cov[t->cur], READ);
    tb[0] = Vk_Tex(&t->color[t->cur], gVk.nearest);
    tb[1] = Vk_Tex(&t->cov[t->cur], gVk.nearest);
    Vk_Begin(&t->color[t->cur ^ 1], 0, &t->cov[t->cur ^ 1], NULL, t->W, t->H);
    Vk_Bind(p, sp, sizeof *u, tb, 2);
    Vk_Draw(4, 0);
    Vk_End();
    t->cur ^= 1;
    t->covValid = TRUE;
}

/* The scale to draw at for a picture shown at scale n (gl_gpu.c, FsrScale) */
static int FsrScale(int n) {
    int s;
    if (V.fsr <= 0 || n < 2) return n;
    s = V.fsr == 1 ? (n * 2 + 1) / 3 : (n + 1) / 2;
    return s < 1 ? 1 : s >= n ? n : s;
}

/* Creates target t's images for a scaled-up picture of w x h. */
static BOOL UpImages(Target *t, int w, int h) {
    if (t->up[0].img && t->upW == w && t->upH == h) return TRUE;
    Vk_ImgFree(&t->up[0]);
    Vk_ImgFree(&t->up[1]);
    Vk_ImgFree(&t->upCov);
    Vk_ImgFree(&t->fsrOut);
    t->upW = t->upH = 0;
    if (!Vk_ImgCreate(&t->up[0], F_COLOR, w, h, 1, 1, U_TARGET) || !Vk_ImgCreate(&t->up[1], F_COLOR, w, h, 1, 1, U_TARGET) ||
        !Vk_ImgCreate(&t->upCov, F_COV, w, h, 1, 1, U_TARGET))
        return FALSE;
    t->upW = w;
    t->upH = h;
    return TRUE;
}

/* FSR 3 / 4: creates target t's images and sizes the upscaler. FALSE: use FSR 1. */
static BOOL TemporalReady(Target *t, int n) {
    int w = t->baseW * n, h = t->baseH * n;
    if (!UpImages(t, w, h)) return FALSE;
    if (!t->fsrOut.img && !Vk_ImgCreate(&t->fsrOut, F_COLOR, w, h, 1, 1, VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT))
        return FALSE;
    if (!t->mv.img && (!Vk_ImgCreate(&t->mv, VK_FORMAT_R16G16_SFLOAT, t->W, t->H, 1, 1, U_TARGET) ||
                       !Vk_ImgCreate(&t->react, F_COV, t->W, t->H, 1, 1, U_TARGET)))
        return FALSE;
    return VkFsr_Size(t->W, t->H, w, h);
}

/* Runs FSR 3 / 4 on target t's picture, drawn with jitter V.jit: the upscaler makes the colours at
 * scale n, and the merge pass adds DS alpha and coverage. FALSE if it failed. */
static BOOL Temporal(Target *t, int n, BOOL reset, const float clear[3]) {
    int w = t->baseW * n, h = t->baseH * n;
    u64 now = Platform_TicksNs();
    float ms = V.tLastNs ? (float)((double)(now - V.tLastNs) / 1e6) : 16.7f;
    VkPipe *p = QuadPipe(&V.merge, SPV(tmerge_fs), 2, TRUE, 2, F_COV, FALSE, 1, 0);
    VkSpan sp;
    VkU_tmerge *u;
    VkTexBind tb[2];
    V.tLastNs = now;
    if (!p->pipe) return FALSE;
    if (!VkFsr_Dispatch(&t->color[t->cur], &t->depth, &t->mv, &t->react, &t->fsrOut, V.jit[0], V.jit[1], reset, ms)) return FALSE;
    sp = Vk_Arena(sizeof *u);
    u = (VkU_tmerge *)sp.ptr;
    if (!u) return FALSE;
    memset(u, 0, sizeof *u);
    u->uSize[0] = t->W;
    u->uSize[1] = t->H;
    u->uOut[0] = w;
    u->uOut[1] = h;
    u->uJitter[0] = V.jit[0];
    u->uJitter[1] = V.jit[1];
    memcpy(u->uClear, clear, sizeof u->uClear);
    Vk_ImgTo(&t->fsrOut, READ);
    Vk_ImgTo(&t->color[t->cur], READ);
    tb[0] = Vk_Tex(&t->fsrOut, gVk.nearest);
    tb[1] = Vk_Tex(&t->color[t->cur], gVk.nearest);
    Vk_Begin(&t->up[1], 0, &t->upCov, NULL, w, h);
    Vk_Bind(p, sp, sizeof *u, tb, 2);
    Vk_Draw(4, 0);
    Vk_End();
    t->upS = n;
    t->upValid = TRUE;
    return TRUE;
}

/* FSR 1 over frame target t's picture: EASU up to scale n, then RCAS (gl_gpu.c, Fsr) */
static void Fsr(Target *t, int n) {
    int w = t->baseW * n, h = t->baseH * n;
    float iw = (float)t->W, ih = (float)t->H, ow = (float)w, oh = (float)h;
    VkPipe *pe = QuadPipe(&V.easu, SPV(easu_fs), 2, TRUE, 2, F_COV, FALSE, 1, 0);
    VkPipe *pr = QuadPipe(&V.rcas, SPV(rcas_fs), 2, TRUE, 1, F_COLOR, FALSE, 1, 0);
    VkSpan se = Vk_Arena(sizeof(VkU_easu)), sr = Vk_Arena(sizeof(VkU_rcas));
    VkU_easu *ue = (VkU_easu *)se.ptr;
    VkU_rcas *ur = (VkU_rcas *)sr.ptr;
    VkTexBind tb[2];
    if (!ue || !ur || !pe->pipe || !pr->pipe || !UpImages(t, w, h)) return;
    t->upS = n;
    memset(ue, 0, sizeof *ue);
    ue->uHaveCov = t->covValid;
    ue->uSize[0] = t->W;
    ue->uSize[1] = t->H;
    ue->uCon0[0] = iw / ow;
    ue->uCon0[1] = ih / oh;
    ue->uCon0[2] = 0.5f * iw / ow - 0.5f;
    ue->uCon0[3] = 0.5f * ih / oh - 0.5f;
    ue->uCon1[0] = 1.0f / iw;
    ue->uCon1[1] = 1.0f / ih;
    ue->uCon1[2] = 1.0f / iw;
    ue->uCon1[3] = -1.0f / ih;
    ue->uCon2[0] = -1.0f / iw;
    ue->uCon2[1] = 2.0f / ih;
    ue->uCon2[2] = 1.0f / iw;
    ue->uCon2[3] = 2.0f / ih;
    ue->uCon3[1] = 4.0f / ih;
    Vk_ImgTo(&t->color[t->cur], READ);
    Vk_ImgTo(&t->cov[t->cur], READ);
    tb[0] = Vk_Tex(&t->color[t->cur], gVk.nearest);
    tb[1] = Vk_Tex(&t->cov[t->cur], gVk.nearest);
    Vk_Begin(&t->up[0], 0, &t->upCov, NULL, w, h);
    Vk_Bind(pe, se, sizeof *ue, tb, 2);
    Vk_Draw(4, 0);
    Vk_End();
    /* RCAS reads upCov */
    memset(ur, 0, sizeof *ur);
    ur->uSize[0] = w;
    ur->uSize[1] = h;
    ur->uCon[0] = (float)pow(2.0, -0.2); /* 0.2 stops below the sharpest, as in AMD's sample */
    Vk_ImgTo(&t->up[0], READ);
    Vk_ImgTo(&t->upCov, READ);
    tb[0] = Vk_Tex(&t->up[0], gVk.nearest);
    tb[1] = Vk_Tex(&t->upCov, gVk.nearest);
    Vk_Begin(&t->up[1], 0, NULL, NULL, w, h);
    Vk_Bind(pr, sr, sizeof *ur, tb, 2);
    Vk_Draw(4, 0);
    Vk_End();
    t->upValid = TRUE;
}

static void Render3dDo(const HwAccel3d *f, Target *t, BOOL temporal) {
    Target *d = t;
    int i, n, rs = FsrScale(V.scale);
    GpuTex_Frame();
    if (!TargetSize(t, f->w, f->h, rs, 1)) return;
    if (temporal && TemporalReady(t, V.scale)) {
        u32 cc = Rr32(f->rregs, RR_CLEAR_COLOR);
        float clear[3];
        BOOL reset = !V.tLive;
        clear[0] = (float)Exp6((int)(cc & 31)) / 63.0f;
        clear[1] = (float)Exp6((int)((cc >> 5) & 31)) / 63.0f;
        clear[2] = (float)Exp6((int)((cc >> 10) & 31)) / 63.0f;
        t->upValid = FALSE;
        t->serial = f->serial;
        t->tv = f->tv;
        t->valid = TRUE;
        t->covValid = FALSE;
        VkFsr_Jitter(&V.jit[0], &V.jit[1]);
        t->motion = TRUE;
        for (i = 0; i < f->nlist; i++) {
            DrawList(f, &f->list[i], t, i == 0);
            if (f->list[i].cut) reset = TRUE;
        }
        t->motion = FALSE;
        if (Temporal(t, V.scale, reset, clear)) {
            V.tLive = TRUE;
            return;
        }
        /* it failed: draw this picture again without it, and use FSR 1 from now on */
        V.tFailed = TRUE;
        V.temporal = FALSE;
    } else if (temporal) {
        V.tFailed = TRUE;
        V.temporal = FALSE;
    }
    if (t == &V.ip) V.tLive = FALSE;
    t->upValid = FALSE;
    t->serial = f->serial;
    t->tv = f->tv;
    t->valid = TRUE;
    t->covValid = FALSE;
    /* MSAA: draw into the multisampled target and resolve into the frame's */
    n = MsSamples(t->W, t->H);
    if (n > 1 && TargetSize(&V.ms, f->w, f->h, rs, n)) d = &V.ms;
    else if (V.ms.color[0].img) TargetFree(&V.ms);
    for (i = 0; i < f->nlist; i++) DrawList(f, &f->list[i], d, i == 0);
    if (f->nlist == 0) DrawList(f, NULL, d, TRUE);
    if (d != t) Resolve(t, d);
    if (V.fxaa) Fxaa(t);
    if (rs < V.scale) Fsr(t, V.scale);
}

static void Render3d(void *user, const HwAccel3d *f) {
    u64 t0;
    (void)user;
    if (gGpuStat.on < 0) gGpuStat.on = getenv("RH_GLSTAT") != NULL;
    t0 = Platform_TicksNs();
    Render3dDo(f, &V.tgt[f->serial & 1], FALSE);
    gGpuStat.renderNs += Platform_TicksNs() - t0;
    if (gGpuStat.on && ++gGpuStat.frames == 600) {
        Port_Log("vk 3d frame ms: render %.2f read %.2f compose %.2f; reads %u, textures hashed %u (%.0f KB), uploaded %u, cached %d; "
                 "in between: %u frames, %.2f ms each\n",
                 gGpuStat.renderNs / 600e6, gGpuStat.readNs / 600e6, gGpuStat.composeNs / 600e6, gGpuStat.reads,
                 gGpuStat.hashes, gGpuStat.hashBytes / 1024.0, gGpuStat.uploads, GpuTex_Count(), gGpuStat.ipFrames,
                 gGpuStat.ipFrames ? gGpuStat.ipNs / 1e6 / gGpuStat.ipFrames : 0.0);
        memset(&gGpuStat, 0, sizeof gGpuStat);
        gGpuStat.on = 1;
    }
}

/* Draws a frame in between (hw_interp) into V.ip (gl_gpu.c, Render3dIp). */
static void Render3dIp(void *user, const HwAccel3d *f) {
    u64 t0 = Platform_TicksNs();
    (void)user;
    int i;
    BOOL temporal = V.temporal && f != NULL && f->nlist > 0;
    if (!f) {
        V.ipOn = FALSE;
        V.tLive = FALSE;
        return;
    }
    for (i = 0; i < f->nlist; i++)
        if (!f->list[i].prev) temporal = FALSE;
    if (!temporal) V.tLive = FALSE; /* a picture without motion ends the upscaler's history */
    Render3dDo(f, &V.ip, temporal);
    V.ipOn = V.ip.valid;
    gGpuStat.ipNs += Platform_TicksNs() - t0;
    gGpuStat.ipFrames++;
}

/* ==================================================================== */
/* Read back, hand over                                                 */
/* ==================================================================== */

static void Read3d(void *user, u32 serial, u16 *color, u8 *alpha, int w, int h) {
    Target *t = &V.tgt[serial & 1];
    u64 t0 = Platform_TicksNs();
    const u8 *px = NULL;
    int x, y;
    (void)user;
    if (t->valid && t->serial == serial) px = Vk_ImgReadAsync(&t->color[t->cur]);
    if (!px) {
        /* nothing new to be had: keep the picture already there rather than blink */
        if (V.readW == w && V.readH == h) return;
        memset(color, 0, (size_t)(w * h) * sizeof(u16));
        memset(alpha, 0, (size_t)(w * h));
        return;
    }
    V.readW = w;
    V.readH = h;
    /* the nearest pixels of the picture at w x h; its rows run from the bottom */
    for (y = 0; y < h; y++) {
        int sy = (int)(((double)(h - 1 - y) + 0.5) * t->H / h);
        for (x = 0; x < w; x++) {
            int sx = (int)(((double)x + 0.5) * t->W / w);
            const u8 *s = px + ((size_t)sy * (size_t)t->W + (size_t)sx) * 4;
            int r = (s[0] * 63 + 127) / 255, g = (s[1] * 63 + 127) / 255, b = (s[2] * 63 + 127) / 255;
            int a = s[3] ? (s[3] * 32 + 127) / 255 - 1 : 0;
            color[y * w + x] = (u16)((r >> 1) | ((g >> 1) << 5) | ((b >> 1) << 10));
            alpha[y * w + x] = (u8)(a < 0 ? 0 : a > 31 ? 31 : a);
        }
    }
    gGpuStat.readNs += Platform_TicksNs() - t0;
    gGpuStat.reads++;
}

static void Load3d(void *user, u32 serial, u32 tv, const u16 *color, const u8 *alpha, int w, int h) {
    Target *t = &V.tgt[serial & 1];
    int baseW = tv ? HW_TV_FRAME_W(tv) : SCR_W, baseH = tv ? HW_TV_H : SCR_H, s = w / baseW, y, x;
    static u32 px[HW_TV_WMAX * HW_TV_H * 4];
    (void)user;
    if (s < 1 || w != baseW * s || h != baseH * s || w * h > HW_TV_WMAX * HW_TV_H * 4) {
        t->valid = FALSE;
        return;
    }
    if (!TargetSize(t, baseW, baseH, s, 1)) return;
    t->serial = serial;
    t->tv = tv;
    t->valid = TRUE;
    t->covValid = FALSE;
    t->upValid = FALSE;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            u16 c = color[(h - 1 - y) * w + x];
            int a = alpha[(h - 1 - y) * w + x];
            u32 r = (u32)(((c & 31) << 1) * 255 + 31) / 63, g = (u32)((((c >> 5) & 31) << 1) * 255 + 31) / 63,
                b = (u32)((((c >> 10) & 31) << 1) * 255 + 31) / 63;
            u32 av = a ? (u32)((a + 1) * 255 + 16) / 32 : 0;
            px[y * w + x] = r | (g << 8) | (b << 16) | (av << 24);
        }
    }
    Vk_ImgUpload(&t->color[t->cur], px, (size_t)w * (size_t)h * 4);
}

/* ==================================================================== */
/* Composition                                                          */
/* ==================================================================== */

static VkImg *ComposeScreen(int i, const u16 *rec, int w, int h, BOOL dsScreen) {
    u32 serial = gpu2d_records_3d();
    Target *t = &V.tgt[serial & 1];
    BOOL have = t->valid && t->serial == serial;
    int n = V.scale;
    VkPipe *p = QuadPipe(&V.compose, SPV(compose_fs), 3, TRUE, 1, F_COLOR, FALSE, 1, 0);
    VkSpan sp;
    VkU_compose *u;
    VkTexBind tb[3];
    VkImg *c3d = &V.dummy, *cov = &V.dummy;
    /* hw_interp: show the frame in between, if it is for the same kind of screen */
    if (V.ipOn && V.ip.valid && t->valid && (V.ip.tv & ~(u32)HW_TV_LAYER1) == (t->tv & ~(u32)HW_TV_LAYER1)) {
        t = &V.ip;
        have = TRUE;
    }
    /* no tv frame this time: the last one stays up */
    if (!rec) return V.out[i].img ? &V.out[i] : NULL;
    if (!V.rec[i].img || V.rec[i].w != w || V.rec[i].h != h) {
        Vk_ImgFree(&V.rec[i]);
        if (!Vk_ImgCreate(&V.rec[i], VK_FORMAT_R16G16B16A16_UINT, w, h, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT))
            return NULL;
    }
    if (!V.out[i].img || V.out[i].w != w * n || V.out[i].h != h * n) {
        Vk_ImgFree(&V.out[i]);
        if (!Vk_ImgCreate(&V.out[i], F_COLOR, w * n, h * n, VK_IMG_MIPS, 1, U_TARGET | U_XFER)) return NULL;
    }
    Vk_ImgUpload(&V.rec[i], rec, (size_t)w * (size_t)h * 8);
    sp = Vk_Arena(sizeof *u);
    u = (VkU_compose *)sp.ptr;
    if (!u || !p->pipe) return NULL;
    memset(u, 0, sizeof *u);
    u->uN = n;
    u->uRecSize[0] = w;
    u->uRecSize[1] = h;
    u->uHave3d = have;
    u->uValidW = w;
    if (have) {
        /* record pixel p shows 3D pixel p + off (gl_gpu.c, ComposeScreen) */
        int ox = 0, oy = 0, recSide = dsScreen ? 0 : (w - HW_TV_W) / 2;
        if (t->tv && dsScreen) {
            ox = HW_TV_ORIGIN_X + HW_TV_SIDE(t->tv);
            oy = HW_TV_ORIGIN_Y;
        } else if (!t->tv && !dsScreen) {
            ox = -HW_TV_ORIGIN_X - recSide;
            oy = -HW_TV_ORIGIN_Y;
        } else if (t->tv) {
            ox = HW_TV_SIDE(t->tv) - recSide;
        }
        u->uOff[0] = ox;
        u->uOff[1] = oy;
        u->u3dBase[0] = t->baseW;
        u->u3dBase[1] = t->baseH;
        u->u3dS = t->upValid ? t->upS : t->S;
        c3d = t->upValid ? &t->up[1] : &t->color[t->cur];
        if (t->covValid || t->upValid) {
            cov = t->upValid ? &t->upCov : &t->cov[t->cur];
            u->uCov = 1;
        }
    }
    Vk_ImgTo(c3d, READ);
    Vk_ImgTo(cov, READ);
    tb[0] = Vk_Tex(&V.rec[i], gVk.nearest);
    tb[1] = Vk_Tex(c3d, gVk.nearest);
    tb[2] = Vk_Tex(cov, gVk.nearest);
    Vk_Begin(&V.out[i], 0, NULL, NULL, w * n, h * n);
    Vk_Bind(p, sp, sizeof *u, tb, 3);
    Vk_Draw(4, 0);
    Vk_End();
    return &V.out[i];
}

static void Compose(void *user, PlatformVkScreens *out) {
    u64 t0 = Platform_TicksNs();
    (void)user;
    out->img[PORT_SCREEN_TOP] = ComposeScreen(0, gpu2d_records(0), SCR_W, SCR_H, TRUE);
    out->img[PORT_SCREEN_BOTTOM] = ComposeScreen(1, gpu2d_records(1), SCR_W, SCR_H, TRUE);
    out->img[PORT_SCREEN_TV] = ComposeScreen(2, gpu2d_tv_records(), gpu2d_tv_width(), HW_TV_H, FALSE);
    gGpuStat.composeNs += Platform_TicksNs() - t0;
}

/* ==================================================================== */
/* Lifetime                                                             */
/* ==================================================================== */

static const HwAccel kAccel = { Render3d, Read3d, Load3d, NULL, Render3dIp };

/* The texture cache's backend (gpu_shared.h) */
static u64 TexCreate(int w, int h) {
    VkImg *im = (VkImg *)calloc(1, sizeof *im);
    if (!im) return 0;
    if (!Vk_ImgCreate(im, F_COLOR, w, h, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) {
        free(im);
        return 0;
    }
    return (u64)(uintptr_t)im;
}

static void TexUpload(u64 tex, int w, int h, const u32 *rgba) {
    if (tex) Vk_ImgUpload((VkImg *)(uintptr_t)tex, rgba, (size_t)w * (size_t)h * 4);
}

static void TexDestroy(u64 tex) {
    VkImg *im = (VkImg *)(uintptr_t)tex;
    if (!im) return;
    Vk_ImgFree(im);
    free(im);
}

static const GpuTexBackend kVkTex = { TexCreate, TexUpload, TexDestroy };

static void FreeVk(void) {
    int i;
    Vk_Flush(TRUE);
    GpuTex_Clear();
    for (i = 0; i < 2; i++) TargetFree(&V.tgt[i]);
    TargetFree(&V.ip);
    TargetFree(&V.ms);
    Vk_ImgFree(&V.clearImg);
    Vk_ImgFree(&V.dummy);
    for (i = 0; i < 3; i++) {
        Vk_ImgFree(&V.rec[i]);
        Vk_ImgFree(&V.out[i]);
    }
    for (i = 0; i < PP_COUNT; i++) Vk_PipeFree(&V.poly[i]);
    for (i = 0; i < 4; i++) {
        Vk_PipeFree(&V.clearA[i]);
        Vk_PipeFree(&V.clearB[i]);
        Vk_PipeFree(&V.stencil[i]);
        Vk_PipeFree(&V.post[i]);
    }
    Vk_PipeFree(&V.resolve);
    Vk_PipeFree(&V.fxaaP);
    Vk_PipeFree(&V.easu);
    Vk_PipeFree(&V.rcas);
    Vk_PipeFree(&V.compose);
    Vk_PipeFree(&V.merge);
    for (i = 0; i < 4; i++) Vk_PipeFree(&V.polyMv[i]);
    VkFsr_Shutdown();
    Vk_Flush(TRUE);
    memset(&V, 0, sizeof V);
}

static BOOL MakeVk(void) {
    static const u32 none = 0;
    memset(&V, 0, sizeof V);
    GpuTex_Init(&kVkTex);
    if (!Vk_ImgCreate(&V.dummy, F_COLOR, 1, 1, 1, 1, VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT)) return FALSE;
    Vk_ImgUpload(&V.dummy, &none, 4);
    /* create the pipelines every frame needs now, so that a shader the driver rejects fails here */
    if (!PolyPipe(PP_DEPTH_WRITE)->pipe || !QuadPipe(&V.compose, SPV(compose_fs), 3, TRUE, 1, F_COLOR, FALSE, 1, 0)->pipe) {
        FreeVk();
        return FALSE;
    }
    V.ready = TRUE;
    return TRUE;
}

/* The internal scale (gl_gpu.c, WantScale) */
static int WantScale(void) {
    int s = Port_GetInternalScale(), w = 0, h = 0, d = Port_GetConfig()->downsample;
    if (s <= 0) {
        Platform_GetOutputSize(&w, &h);
        s = (h + HW_TV_H - 1) / HW_TV_H;
    }
    s = s < 1 ? 1 : s > MAX_SCALE ? MAX_SCALE : s;
    while (d > 1 && s * d > MAX_SCALE) d /= 2;
    if (d < 1) d = 1;
    Platform_SetGlDownsample(d);
    return s * d;
}

static void Settings(void) {
    V.scale = WantScale();
    V.filter = Port_GetTextureFilter();
    V.msaa = Port_GetConfig()->msaa;
    V.fxaa = Port_GetConfig()->fxaa;
    V.fsr = Port_GetConfig()->fsr;
    if (V.fsrVersion != Port_GetConfig()->fsrVersion) V.tFailed = FALSE; /* changed: retry */
    V.fsrVersion = Port_GetConfig()->fsrVersion;
    /* AMD's upscalers need a Vulkan device, not Direct3D */
    V.temporal = V.fsr > 0 && V.fsrVersion == 0 && !V.tFailed && !gVk.d3d && FsrScale(V.scale) < V.scale && VkFsr_Available();
}

void VkGpu_Stop(void) {
    if (V.on) hw_accel_set(NULL); /* reads the 3D picture back, so the device must still be up */
    V.on = FALSE;
    Platform_SetVkCompose(NULL, NULL);
    if (V.ready) FreeVk();
    Platform_UseVk(0);
    V.api = 0;
}

BOOL VkGpu_Frame(int api) {
    if (V.on && V.api != api) VkGpu_Stop();
    if (!V.on) {
        if (Platform_UseVk(api) != api || !MakeVk()) {
            if (V.ready) FreeVk();
            Platform_UseVk(0);
            return FALSE;
        }
        V.api = api;
        Settings();
        Platform_SetVkCompose(Compose, NULL);
        hw_accel_set(&kAccel);
        V.on = TRUE;
    }
    Settings();
    return TRUE;
}

int VkGpu_On(void) {
    return V.on ? V.api : 0;
}

int VkGpu_Scale(void) {
    return V.on ? V.scale : 1;
}

BOOL VkGpu_Temporal(void) {
    return V.on && V.temporal;
}

const char *VkGpu_Upscaler(void) {
    if (!V.on || V.fsr <= 0 || FsrScale(V.scale) >= V.scale) return "";
    if (V.temporal && VkFsr_Name()[0]) return VkFsr_Name();
    return V.temporal ? "FSR 3 / 4" : "FSR 1";
}

void VkGpu_Shutdown(void) {
    if (V.on || V.ready) VkGpu_Stop();
    free((void *)sBatchTex);
    sBatchTex = NULL;
    sBatchTexCap = 0;
}

#endif /* RH_VULKAN */
