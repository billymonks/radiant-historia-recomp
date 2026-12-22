/*
 * DS 3D engine: geometry engine and software renderer.
 *
 * Commands run as soon as they arrive. SWAP_BUFFERS closes the polygon list, and the next V-blank
 * renders it. gpu3d_get_line() returns that frame until the next one.
 *
 * In the tv layout (hw.h, tv_port.h) a list is rendered at 320x240 times hw_tv_scale.
 *
 * Fixed point: matrices and clip coordinates are 20.12, vertices 4.12, texture coordinates 12.4,
 * normals and light vectors 1.0.9. Screen positions are whole pixels, except with hw_precise_geom
 * or on a scaled Dreamcast tv list.
 */

#include <math.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

#include "hw.h"
#include "state.h"

/* GPU3D_CEILING is for benchmarks only: it drops every geometry command but the buffer swap, to
 * measure a frame without the 3D engine. Nothing is drawn. */
#ifdef GPU3D_CEILING
#define GPU3D_CEIL(x) x
#else
#define GPU3D_CEIL(x)
#endif

#define SCR_W 256
#define SCR_H 192

/* Largest render target: the widest tv screen at its largest scale. A snapshot holds a 320x240
 * frame (TV_PIXELS). */
#define TV_PIXELS (HW_TV_W * HW_TV_H)
#ifndef HW_GPU_EXTERNAL
#define RMAX_PIXELS (HW_TV_WMAX * HW_TV_H * HW_TV_MAX_SCALE * HW_TV_MAX_SCALE)
#else
#define RMAX_PIXELS 1 /* nothing is rasterized here (hw.h) */
#endif

#define POLY_MAX 2048    /* polygon list RAM */
#define VRAM_VTX_MAX 6144 /* vertex RAM */
#define POLY_VTX_MAX 10  /* quad clipped by 6 planes */
/* Screen vertices one list holds. Every polygon fits at the default. The Dreamcast build sets fewer
 * to save memory and drops the polygons past it. */
#ifndef GPU3D_VTX_MAX
#define GPU3D_VTX_MAX (POLY_MAX * POLY_VTX_MAX)
#endif
#define CLIP_BUF 24
/* Sizes of a polygon and a vertex in a snapshot (the PC's Poly and SVtx) */
#define HW_POLY_STATE_SIZE 24
#define HW_VTX_STATE_SIZE 36

/* POLYGON_ATTR */
#define PA_BACK (1u << 6)
#define PA_FRONT (1u << 7)
#define PA_TRANS_DEPTH (1u << 11)
#define PA_FAR_CLIP (1u << 12)
#define PA_1DOT (1u << 13)
#define PA_DEPTH_EQUAL (1u << 14)
#define PA_FOG (1u << 15)

/* DISP3DCNT */
#define D3_TEXTURE (1u << 0)
#define D3_HIGHLIGHT (1u << 1)
#define D3_ALPHA_TEST (1u << 2)
#define D3_BLEND (1u << 3)
#define D3_EDGE (1u << 5)
#define D3_FOG_ALPHA (1u << 6)
#define D3_FOG (1u << 7)
#define D3_UNDERFLOW (1u << 12)
#define D3_OVERFLOW (1u << 13)
#define D3_CLEAR_IMAGE (1u << 14)
#define D3_CTRL_MASK 0x4FFFu

/* Rendering register block 0x04000320-0x040003BF, byte offsets from 0x320 */
#define RR_EDGE_COLOR 0x10
#define RR_ALPHA_REF 0x20
#define RR_CLEAR_COLOR 0x30
#define RR_CLEAR_DEPTH 0x34
#define RR_CLRIMAGE_OFS 0x36
#define RR_FOG_COLOR 0x38
#define RR_FOG_OFFSET 0x3C
#define RR_FOG_TABLE 0x40
#define RR_TOON_TABLE 0x60
#define RR_SIZE 0xA0

/* Per-pixel attribute flags */
#define PF_TRANS 0x01
#define PF_FOG 0x02
#define PF_EDGE 0x04
#define PF_BACK 0x08

typedef struct {
    s32 m[16]; /* row major, row vector times matrix */
} Mtx;

/* Vertex in clip space, before projection. */
typedef struct {
    s32 pos[4]; /* x, y, z, w (20.12) */
    s32 col[3]; /* 6-bit color with 4 fraction bits */
    s32 tc[2];  /* S, T (12.4) */
} CVtx;

/* Copies field by field: on some targets (the SH-4) a struct assignment is a memcpy call. */
static inline void cv_copy(CVtx *d, const CVtx *s) {
    d->pos[0] = s->pos[0];
    d->pos[1] = s->pos[1];
    d->pos[2] = s->pos[2];
    d->pos[3] = s->pos[3];
    d->col[0] = s->col[0];
    d->col[1] = s->col[1];
    d->col[2] = s->col[2];
    d->tc[0] = s->tc[0];
    d->tc[1] = s->tc[1];
}

/* A vertex in screen space, as stored in vertex RAM, and a polygon of a list (hw.h) */
typedef HwVtx SVtx;
typedef HwPoly Poly;
#ifndef HW_GPU_EXTERNAL
typedef char PolyStateSizeCheck[(sizeof(Poly) == HW_POLY_STATE_SIZE && sizeof(SVtx) == HW_VTX_STATE_SIZE) ? 1 : -1];
#endif

#ifndef HW_GPU_EXTERNAL
/* Frame interpolation (hw.h, hw_interp): a polygon before culling, clipping and projection, with
 * what is needed to repeat those at other vertex positions, and the keys that find it in the next
 * list. */
typedef struct {
    u32 key1;  /* hash of the vertices, kind, texture and its coordinates */
    u32 key2;  /* hash of the vertices, kind and texture format */
    u32 attr, tex, pltt, dot1;
    u8 n;
    u8 tvVp;   /* as Poly.tvVp */
    u8 vpTv;   /* vp is in tv pixels */
    u8 pad;
    s16 vp[4]; /* the viewport: x1, y1, x2, y2 */
    s32 anc[4]; /* clip-space position of the model's origin (ip_anchor) */
    CVtx v[4];
} IpSrc;
#define IP_SRC_MAX 8192
#endif

typedef struct {
    Poly poly[POLY_MAX];
#ifdef HW_GPU_EXTERNAL
    SVtx *vtx; /* GPU3D_VTX_MAX entries of sVtxBuf; the backend may swap it (Hw3dList.spare) */
#else
    SVtx vtx[GPU3D_VTX_MAX];
#endif
    int npoly;
    int nvtx; /* entries used in vtx[] */
    int vram; /* vertex RAM entries as hardware counts them (strips share vertices) */
    u32 tv;   /* HW_TV_* bits: rendered for the tv screen */
#ifdef HW_GPU_EXTERNAL
    float wmin, wmax; /* clip w of the vertices */
    int ncls;         /* depth classes of the polygons (hw.h) */
    float depA[HW_DEPTH_CLASSES], depB[HW_DEPTH_CLASSES];
#else
    /* For a hardware renderer (hw.h): unrounded x, y of each vertex. subOk: every polygon of the
     * list has them. */
    float sub[GPU3D_VTX_MAX][2];
    BOOL subOk;
    /* hw_interp: the polygons as assembled, IP_SRC_MAX of them, allocated when first needed. Not in
     * a snapshot. */
    IpSrc *ip;
    int nip;
    BOOL ipAll; /* ip holds every polygon of the list */
#endif
} PolyList;

static struct {
    /* rendering registers */
    u32 disp3dcnt;  /* control bits */
    u32 dispStatus; /* bits 12-13 */
    u32 rregs[RR_SIZE / 4];
    u32 dot1Depth;

    /* GXSTAT */
    u32 irqMode;
    BOOL stackError;
    BOOL boxResult;

    s32 posResult[4];
    s16 vecResult[3];

    /* matrices */
    int mtxMode;
    Mtx proj, pos, vec, tex, clip;
    BOOL clipDirty;
    Mtx projStack, texStack;
    Mtx posStack[32], vecStack[32];
    int projSP, texSP, posSP;

    /* command decoding */
    u32 packCmds;
    int packLeft;
    u8 fifoCmd;
    int fifoNeed, fifoHave;
    u32 fifoParam[32];
    u8 portCmd;
    int portNeed, portHave;
    u32 portParam[32];

    /* current vertex attributes */
    s16 vtx[3];
    u8 color[3]; /* 5 bit */
    s16 texRaw[2];
    s16 texCur[2];
    u32 polyAttrNext, polyAttr;
    u32 texParam, pltt;

    /* lighting */
    s32 lightDir[4][3]; /* transformed, 12 fraction bits */
    s32 halfVec[4][3];
    u16 lightColor[4];
    u16 diffuse, ambient, specular, emission;
    BOOL shinTable;
    u8 shininess[128];

    /* primitive assembly */
    BOOL inBegin;
    int primType;
    int primCount;
    BOOL stripOdd;
    BOOL stripPrevOk;
    CVtx prim[4];

    int vpX1, vpY1, vpX2, vpY2;
    /* tv layout: the viewport in tv pixels (TV_PORT_VIEWPORT_*), in use while tvVp is set, and the
     * tv screen request for the list being built (TV_PORT_SCREEN) */
    BOOL tvVp;
    int tvX1, tvY1, tvX2, tvY2;
    u32 tvScreen;

    /* polygon lists */
    int build;
    int pending;
    BOOL swapPending;
    u32 swapParam;
} gx RT_HOTDATA; /* used by the vertex path at every command (hw.h) */

/* sLists holds the list being built (gx.build) and the closed one (gx.pending). The list latched
 * at V-blank is rendered at line 214, once the game has uploaded textures and set registers. It
 * stays in sLists[sRenderFrom] until that list is reused or saved, when it trades places with
 * sRenderList. */
static PolyList sListBuf[3];
#ifdef HW_GPU_EXTERNAL
static SVtx sVtxBuf[3][GPU3D_VTX_MAX] __attribute__((aligned(32)));
#endif
RT_HOTDATA static PolyList *sLists[2] = { &sListBuf[0], &sListBuf[1] };
static PolyList *sRenderList = &sListBuf[2];
static u32 sRenderParam;
static BOOL sRenderPending;
static int sRenderFrom = -1;

static void copy_list(PolyList *dst, const PolyList *src) {
    dst->npoly = src->npoly;
    dst->nvtx = src->nvtx;
    dst->vram = src->vram;
    dst->tv = src->tv;
#ifdef HW_GPU_EXTERNAL
    dst->wmin = src->wmin;
    dst->wmax = src->wmax;
    dst->ncls = src->ncls;
    memcpy(dst->depA, src->depA, sizeof dst->depA);
    memcpy(dst->depB, src->depB, sizeof dst->depB);
#else
    dst->subOk = src->subOk;
    if (src->subOk) memcpy(dst->sub, src->sub, sizeof(float) * 2 * (size_t)src->nvtx);
#endif
    memcpy(dst->poly, src->poly, sizeof(Poly) * (size_t)src->npoly);
    memcpy(dst->vtx, src->vtx, sizeof(SVtx) * (size_t)src->nvtx);
}

static void render_list_own(void) {
    if (sRenderFrom >= 0) {
        PolyList *t = sRenderList;
        sRenderList = sLists[sRenderFrom];
        sLists[sRenderFrom] = t;
    }
    sRenderFrom = -1;
}

static PolyList *render_src(void) {
    return sRenderFrom >= 0 ? sLists[sRenderFrom] : sRenderList;
}

int hw_tv_scale = 1;
int hw_tex_filter; /* hw.h: 1 filters repeated textures, 2 every 3D texture */
#ifndef HW_GPU_EXTERNAL
int hw_tv_side;      /* hw.h: the extra width of a tv frame at each side */
int hw_precise_geom; /* hw.h: matrices and vertices finer than the DS's */
int hw_guard_band = 1; /* hw.h: a hardware renderer cuts the frame's sides itself */
int hw_interp;       /* hw.h: keep the lists' polygons for frames in between */
int hw_motion;       /* hw.h: give each vertex's place in the previous picture */
int hw_interp_flat;  /* hw.h: interpolate 2D polygons too (a battle's sprites) */
int hw_interp_event; /* hw.h: the dual 3D belongs to an event (HW_INTERP_EVENT...) */
#ifndef HW_GPU_EXTERNAL
static float (*sIpPrevOut)[2]; /* ip_build: where the vertices' earlier places go */
#endif
static void gp_vertex(s32 *pos);
static void ip_record(PolyList *pl, const CVtx *const *in, int n);
static u32 sVtxKey;     /* hw_interp: hash of the last vertex's model-space position */
static u32 sPrimKey[4]; /* the same for the vertices in gx.prim */
static u32 sEmitKey[4]; /* the same for the polygon being emitted, in its order */
static s32 sIpAnchor[4]; /* ip_anchor */
#endif

/* RH_GXSTAT=N: every N frames, prints what the game sent to the geometry engine per frame: words by
 * the way they came, commands by kind, polygons assembled and why they were dropped. */
#ifdef RT_COUNTERS
static struct {
    int every;
    u32 frames, wFifo, wPort, wBlk, nBlk, nBlkU8, nBlkU64, wBlkU8, wBlkU64, polyIn, swaps;
    u32 cmd[256], rej[6];
    /* Register reads by kind (GXS_RD_*). For reads other than GXSTAT and DISP3DCNT, also the
     * guest's lr at the read and how often it was seen. */
    u32 rd[9], rdLr[32], rdLrN[32];
    /* the polygons kept, by the drawing features they use (GXS_F_*), and swaps by parameter */
    u32 feat[16], swapSort, swapW;
} sGs = { -1 };
enum { GXS_RD_DISP, GXS_RD_RENDER, GXS_RD_STAT, GXS_RD_COUNT, GXS_RD_DOT, GXS_RD_POS, GXS_RD_VEC, GXS_RD_CLIP,
       GXS_RD_VECMTX };
enum { GXS_F_ALL, GXS_F_TRANS, GXS_F_WIRE, GXS_F_DECAL, GXS_F_TOON, GXS_F_SHADOW, GXS_F_ID, GXS_F_TDEPTH,
       GXS_F_EQUAL, GXS_F_FOG, GXS_F_1DOT, GXS_F_TEXA, GXS_F_UNTEX, GXS_F_TCNORMAL, GXS_F_TCVERTEX, GXS_F_TCTEX };
#define GXS(x) do { if (sGs.every > 0) { x; } } while (0)
u32 gpu3d_read_lr;
static void gxs_read(int kind) {
    u32 lr = gpu3d_read_lr, i;
    sGs.rd[kind]++;
    if (kind == GXS_RD_STAT || kind == GXS_RD_DISP) return;
    for (i = 0; i < 32 && sGs.rdLrN[i]; i++) {
        if (sGs.rdLr[i] == lr) { sGs.rdLrN[i]++; return; }
    }
    if (i < 32) { sGs.rdLr[i] = lr; sGs.rdLrN[i] = 1; }
}
static void gxs_poly(u32 attr, u32 tex) {
    u32 a = (attr >> 16) & 31, fmt = (tex >> 26) & 7, tc = tex >> 30;
    sGs.feat[GXS_F_ALL]++;
    if (a == 0) sGs.feat[GXS_F_WIRE]++;
    else if (a < 31 || fmt == 1 || fmt == 6) sGs.feat[GXS_F_TRANS]++;
    switch ((attr >> 4) & 3) {
    case 1: sGs.feat[GXS_F_DECAL]++; break;
    case 2: sGs.feat[GXS_F_TOON]++; break;
    case 3: sGs.feat[GXS_F_SHADOW]++; break;
    }
    if ((attr >> 24) & 63) sGs.feat[GXS_F_ID]++;
    if (attr & PA_TRANS_DEPTH) sGs.feat[GXS_F_TDEPTH]++;
    if (attr & PA_DEPTH_EQUAL) sGs.feat[GXS_F_EQUAL]++;
    if (attr & PA_FOG) sGs.feat[GXS_F_FOG]++;
    if (attr & PA_1DOT) sGs.feat[GXS_F_1DOT]++;
    if (fmt == 1 || fmt == 6) sGs.feat[GXS_F_TEXA]++;
    if (fmt == 0) sGs.feat[GXS_F_UNTEX]++;
    if (fmt && tc == 1) sGs.feat[GXS_F_TCTEX]++;
    if (fmt && tc == 2) sGs.feat[GXS_F_TCNORMAL]++;
    if (fmt && tc == 3) sGs.feat[GXS_F_TCVERTEX]++;
}
static void gxs_frame(void) {
    static const struct { const char *name; int lo, hi; } G[] = {
        { "mtx mode/push/pop/store/restore", 0x10, 0x14 }, { "mtx identity/load", 0x15, 0x17 },
        { "mtx mult", 0x18, 0x1A }, { "scale/translate", 0x1B, 0x1C }, { "color", 0x20, 0x20 },
        { "normal", 0x21, 0x21 }, { "texcoord", 0x22, 0x22 }, { "vertex", 0x23, 0x28 },
        { "polygon attr", 0x29, 0x29 }, { "tex param/palette", 0x2A, 0x2B }, { "material/light", 0x30, 0x34 },
        { "begin", 0x40, 0x40 }, { "end", 0x41, 0x41 }, { "swap", 0x50, 0x50 }, { "viewport", 0x60, 0x60 },
        { "tests", 0x70, 0x72 } };
    u32 total = 0, kept, f;
    int i, k;
    if (sGs.every < 0) sGs.every = getenv("RH_GXSTAT") ? atoi(getenv("RH_GXSTAT")) : 0;
    if (sGs.every <= 0) return;
    if (++sGs.frames < (u32)sGs.every) return;
    f = sGs.frames;
    for (i = 0; i < 256; i++) total += sGs.cmd[i];
    printf("[gxstat] %u frames, %u swaps. a frame: words %.0f (fifo port %.0f, command ports %.0f, blocks %.0f in %.1f: under 8 words %.0f in %.1f, under 64 %.0f in %.1f)\n",
           f, sGs.swaps, (double)(sGs.wFifo + sGs.wPort + sGs.wBlk) / f, (double)sGs.wFifo / f, (double)sGs.wPort / f,
           (double)sGs.wBlk / f, (double)sGs.nBlk / f, (double)sGs.wBlkU8 / f, (double)sGs.nBlkU8 / f,
           (double)sGs.wBlkU64 / f, (double)sGs.nBlkU64 / f);
    printf("[gxstat] commands %.0f:", (double)total / f);
    for (k = 0; k < (int)(sizeof G / sizeof G[0]); k++) {
        u32 n = 0;
        for (i = G[k].lo; i <= G[k].hi; i++) n += sGs.cmd[i];
        printf(" %s %.1f,", G[k].name, (double)n / f);
    }
    printf("\n");
    kept = sGs.polyIn - sGs.rej[0] - sGs.rej[1] - sGs.rej[2] - sGs.rej[3] - sGs.rej[4] - sGs.rej[5];
    printf("[gxstat] polygons %.1f: kept %.1f, back face %.1f, front face %.1f, off screen %.1f, far plane %.1f, clipped away %.1f, list full %.1f\n",
           (double)sGs.polyIn / f, (double)kept / f, (double)sGs.rej[0] / f, (double)sGs.rej[1] / f, (double)sGs.rej[2] / f,
           (double)sGs.rej[3] / f, (double)sGs.rej[4] / f, (double)sGs.rej[5] / f);
    {
        static const char *const RN[9] = { "DISP3DCNT", "render regs", "GXSTAT", "RAM count", "1-dot depth",
                                           "POS_RESULT", "VEC_RESULT", "CLIPMTX", "VECMTX" };
        static const char *const FN[16] = { "kept", "translucent", "wireframe", "decal", "toon/highlight", "shadow",
                                            "polygon id", "translucent depth write", "depth equal", "fog", "1-dot",
                                            "A3I5/A5I3", "untextured", "texcoord by texcoord", "texcoord by normal",
                                            "texcoord by vertex" };
        printf("[gxstat] reads a frame:");
        for (k = 0; k < 9; k++) printf(" %s %.2f,", RN[k], (double)sGs.rd[k] / f);
        printf("\n[gxstat] reads but GXSTAT by return address:");
        for (k = 0; k < 32 && sGs.rdLrN[k]; k++) printf(" %08X %.2f,", sGs.rdLr[k], (double)sGs.rdLrN[k] / f);
        printf("\n[gxstat] polygons kept a frame:");
        for (k = 0; k < 16; k++) printf(" %s %.1f,", FN[k], (double)sGs.feat[k] / f);
        printf(" swaps manual sort %u, w-buffer %u of %u\n", sGs.swapSort, sGs.swapW, sGs.swaps);
    }
    fflush(stdout);
    i = sGs.every;
    memset(&sGs, 0, sizeof sGs);
    sGs.every = i;
}
#else
#define GXS(x) do { } while (0)
#define gxs_frame() do { } while (0)
#endif

/* Render target: sW x sH of it are in use, sScale pixels to a DS or tv pixel. The DS screen starts
 * sOrgX tv pixels from the left edge of a tv frame. */
static int sW = SCR_W, sH = SCR_H, sScale = 1, sOrgX = HW_TV_ORIGIN_X;
#ifndef HW_GPU_EXTERNAL
static u8 sColR[RMAX_PIXELS], sColG[RMAX_PIXELS], sColB[RMAX_PIXELS]; /* 6 bit */
static u8 sColA[RMAX_PIXELS];                                       /* 5 bit */
static u32 sDepth[RMAX_PIXELS];
static u8 sOpaqueId[RMAX_PIXELS], sTransId[RMAX_PIXELS], sFlags[RMAX_PIXELS], sStencil[RMAX_PIXELS];
#endif

/* Last rendered frame: sOutW x sOutH pixels, with its HW_TV_* bits (0 = a DS frame) */
static u16 sOutColor[RMAX_PIXELS];
static u8 sOutAlpha[RMAX_PIXELS];
static int sOutW = SCR_W, sOutH = SCR_H;
static u32 sOutTv;
#ifndef HW_GPU_EXTERNAL
static void out_hand_over(void);
#endif

#ifndef HW_GPU_EXTERNAL
/* State latched for one render */
static struct {
    u32 disp;
    BOOL wbuffer;
    BOOL debugNoDepth;
    int filter; /* hw_tex_filter: 0, 1 or 2 */
    u32 eqMargin;
    int alphaRef;
    u8 toon[32][3];
    u8 *texPage[32]; /* 16 KB pages of texture slots 0-3 */
    u8 *palPage[6];  /* 16 KB texture palette slots */
} sRC;
#endif

/* ==================================================================== */
/* Small helpers                                                        */
/* ==================================================================== */

static int exp6(int c5) {
    return c5 ? (c5 << 1) | 1 : 0;
}

static int sx10(u32 v) {
    v &= 0x3FF;
    return (v & 0x200) ? (int)v - 0x400 : (int)v;
}

static u32 expand_depth(u32 v) {
    v &= 0x7FFF;
    return v * 0x200 + ((v + 1) >> 15) * 0x1FF;
}

static u32 rreg32(u32 ofs) {
    return gx.rregs[ofs >> 2];
}

static u32 rreg16(u32 ofs) {
    return (gx.rregs[ofs >> 2] >> ((ofs & 2) * 8)) & 0xFFFF;
}

static u32 rreg8(u32 ofs) {
    return (gx.rregs[ofs >> 2] >> ((ofs & 3) * 8)) & 0xFF;
}

/* ==================================================================== */
/* Matrices                                                             */
/* ==================================================================== */

static void mtx_identity(Mtx *m) {
    memset(m, 0, sizeof(*m));
    m->m[0] = m->m[5] = m->m[10] = m->m[15] = 0x1000;
}

/* Sum of four 32x32 products. It wraps like the hardware's accumulator; the unsigned sum keeps the
 * overflow of a garbage matrix defined. */
static s64 mac4(s32 a0, s32 b0, s32 a1, s32 b1, s32 a2, s32 b2, s32 a3, s32 b3) {
    u64 s = (u64)((s64)a0 * b0) + (u64)((s64)a1 * b1) + (u64)((s64)a2 * b2) + (u64)((s64)a3 * b3);
    return (s64)s;
}

/* r = a * b */
static void mtx_mul(Mtx *r, const Mtx *a, const Mtx *b) {
    Mtx t;
    int i, j;
    for (i = 0; i < 4; i++) {
        const s32 *ar = &a->m[i * 4];
        for (j = 0; j < 4; j++) {
            s64 s = mac4(ar[0], b->m[j], ar[1], b->m[4 + j], ar[2], b->m[8 + j], ar[3], b->m[12 + j]);
            t.m[i * 4 + j] = (s32)(s >> 12);
        }
    }
    *r = t;
}

#ifdef HW_GPU_EXTERNAL
static BOOL sClipFOk; /* sClipF is up to date */
#define CLIP_DIRTY() (gx.clipDirty = TRUE, sClipFOk = FALSE)
/* Texture coordinates in single precision, for the renderer only: the current ones (12.4), and the
 * texture matrix terms TEXCOORD uses, divided by 4096. */
RT_HOTDATA static float sTcF[2];
RT_HOTDATA static float sTexF[6];
static BOOL sTexFOk;
#define TEX_DIRTY() (sTexFOk = FALSE)
#else
#define CLIP_DIRTY() (gx.clipDirty = TRUE)
#define TEX_DIRTY() ((void)0)
#endif

static void update_clip(void) {
    if (gx.clipDirty) {
        mtx_mul(&gx.clip, &gx.pos, &gx.proj);
        gx.clipDirty = FALSE;
    }
}

#ifdef HW_GPU_EXTERNAL
/* The clip matrix in single precision, for the external renderer's vertices. The exact one is
 * only computed for POS_TEST, BOX_TEST or a register read. The last row is scaled by 4096,
 * because the vertex is (x y z 1) in 4.12. */
RT_HOTDATA static float sClipF[16] __attribute__((aligned(8)));
static u32 sClipGen; /* counts the matrices sClipF has held (dl_planes, dep_class) */

#ifdef __SH4_SINGLE__
/* On the SH-4 the matrix stays in XMTRX (the second floating-point bank), and FTRV transforms a
 * vertex in one instruction. Nothing else in the program uses XMTRX, and KallistiOS keeps both
 * banks across interrupts and thread switches. */
#define GPU3D_FTRV 1
static void xmtrx_load(const float *m) {
    __asm__ __volatile__("fschg\n\t"
                         "fmov.d @%0+,xd0\n\t"
                         "fmov.d @%0+,xd2\n\t"
                         "fmov.d @%0+,xd4\n\t"
                         "fmov.d @%0+,xd6\n\t"
                         "fmov.d @%0+,xd8\n\t"
                         "fmov.d @%0+,xd10\n\t"
                         "fmov.d @%0+,xd12\n\t"
                         "fmov.d @%0+,xd14\n\t"
                         "fschg\n"
                         : "+r"(m)
                         :
                         : "memory");
}

/* (x y z 1) times the matrix */
static inline void xmtrx_apply(float x, float y, float z, float *out) {
    register float v0 __asm__("fr0") = x;
    register float v1 __asm__("fr1") = y;
    register float v2 __asm__("fr2") = z;
    register float v3 __asm__("fr3") = 1.0f;
    __asm__ __volatile__("ftrv xmtrx,fv0" : "+f"(v0), "+f"(v1), "+f"(v2), "+f"(v3));
    out[0] = v0;
    out[1] = v1;
    out[2] = v2;
    out[3] = v3;
}
#endif

/* How depth follows from w under the clip matrix (hw.h, depth classes): depth = A + B / w. B is
 * 0 for an orthographic projection. The renderer uses this to order polygons drawn with
 * different projections, such as the world and the interface over it. */
static float sDepA, sDepB;
static BOOL sDepOk;              /* FALSE: z is not such a function of w */
static u32 sDepGen;              /* the sClipGen sDepCls belongs to */
static const void *sDepList;     /* and the list */
static u8 sDepCls;

static inline float abs_f(float v) {
    return v < 0.0f ? -v : v;
}

static void dep_build(void) {
    const float *m = sClipF;
    float alpha, tol;
    int r = 0, i;
    for (i = 1; i < 3; i++)
        if (abs_f(m[i * 4 + 3]) > abs_f(m[r * 4 + 3])) r = i;
    sDepOk = TRUE;
    sDepA = sDepB = 0.0f;
    if (m[r * 4 + 3] == 0.0f) return;
    alpha = m[r * 4 + 2] / m[r * 4 + 3];
    tol = 1e-3f * abs_f(m[r * 4 + 2]);
    for (i = 0; i < 3; i++)
        if (abs_f(m[i * 4 + 2] - alpha * m[i * 4 + 3]) > tol) sDepOk = FALSE;
    sDepA = 16383.0f + 16384.0f * alpha;
    sDepB = 16384.0f * (m[14] - alpha * m[15]);
    if (sDepB == 0.0f) sDepOk = FALSE;
}

/* Finds the current matrix's class in the list, adding it if it is new. */
__attribute__((noinline)) static void dep_class(PolyList *pl) {
    int i;
    sDepGen = sClipGen;
    sDepList = pl;
    sDepCls = HW_DEPTH_NONE;
    if (!sDepOk) return;
    for (i = 0; i < pl->ncls; i++) {
        if (abs_f(pl->depA[i] - sDepA) <= 0.5f && abs_f(pl->depB[i] - sDepB) <= 1e-4f * abs_f(sDepB)) {
            sDepCls = (u8)i;
            return;
        }
    }
    if (pl->ncls >= HW_DEPTH_CLASSES) return;
    pl->depA[pl->ncls] = sDepA;
    pl->depB[pl->ncls] = sDepB;
    sDepCls = (u8)pl->ncls++;
}

/* The projection puts every vertex outside the view: clip x is twice w whatever the position matrix
 * is. The tv layer hides a world this way (port/tv/battle.c). No vertices are made then. */
RT_HOTDATA static BOOL sAllOut;

__attribute__((noinline)) static void clip_f_build(void) {
    float a[16], b[16] __attribute__((aligned(8))); /* aligned for xmtrx_load */
    int i, j;
    {
        const s32 *jm = gx.proj.m;
        sAllOut = (jm[3] | jm[7] | jm[11] | jm[15]) != 0 && jm[0] == jm[3] * 2 && jm[4] == jm[7] * 2 &&
                  jm[8] == jm[11] * 2 && jm[12] == jm[15] * 2;
    }
#ifdef GPU3D_FTRV
    /* One ftrv per row: the projection goes into XMTRX and each row of the position matrix through
     * it. The product then replaces it in XMTRX for the vertices. */
    (void)a;
    (void)j;
    for (i = 0; i < 16; i++) b[i] = (float)gx.proj.m[i];
    xmtrx_load(b);
    for (i = 0; i < 4; i++) {
        const s32 *ar = &gx.pos.m[i * 4];
        const float k = i < 3 ? 1.0f / (4096.0f * 4096.0f) : 1.0f / 4096.0f;
        register float v0 __asm__("fr0") = (float)ar[0];
        register float v1 __asm__("fr1") = (float)ar[1];
        register float v2 __asm__("fr2") = (float)ar[2];
        register float v3 __asm__("fr3") = (float)ar[3];
        __asm__ __volatile__("ftrv xmtrx,fv0" : "+f"(v0), "+f"(v1), "+f"(v2), "+f"(v3));
        sClipF[i * 4 + 0] = v0 * k;
        sClipF[i * 4 + 1] = v1 * k;
        sClipF[i * 4 + 2] = v2 * k;
        sClipF[i * 4 + 3] = v3 * k;
    }
#ifdef GPU3D_CLIPF_CHECK
    {
        /* Compares with the product in plain C. The difference is relative to the largest term of
         * its row; the worst is printed every 4096 builds. */
        static u32 n;
        static float worst;
        for (i = 0; i < 16; i++) a[i] = (float)gx.pos.m[i];
        for (i = 0; i < 4; i++) {
            const float *ar = &a[i * 4];
            float k = i < 3 ? 1.0f / (4096.0f * 4096.0f) : 1.0f / 4096.0f, big = 0.0f, d[4];
            for (j = 0; j < 4; j++) {
                d[j] = (ar[0] * b[j] + ar[1] * b[4 + j] + ar[2] * b[8 + j] + ar[3] * b[12 + j]) * k;
                if (abs_f(d[j]) > big) big = abs_f(d[j]);
            }
            for (j = 0; j < 4; j++) {
                float e = big > 0.0f ? abs_f(d[j] - sClipF[i * 4 + j]) / big : 0.0f;
                if (e > worst) worst = e;
            }
        }
        if (!(++n & 4095)) printf("[clipf] %u builds, worst difference %g of a row's largest term\n", n, (double)worst);
    }
#endif
    xmtrx_load(sClipF);
#else
    for (i = 0; i < 16; i++) {
        a[i] = (float)gx.pos.m[i];
        b[i] = (float)gx.proj.m[i];
    }
    for (i = 0; i < 4; i++) {
        const float *ar = &a[i * 4];
        float k = i < 3 ? 1.0f / (4096.0f * 4096.0f) : 1.0f / 4096.0f;
        for (j = 0; j < 4; j++) sClipF[i * 4 + j] = (ar[0] * b[j] + ar[1] * b[4 + j] + ar[2] * b[8 + j] + ar[3] * b[12 + j]) * k;
    }
#endif
    sClipGen++;
    sClipFOk = TRUE;
    dep_build();
}

static inline void update_clip_f(void) {
    if (!sClipFOk) clip_f_build();
}
#endif

static void mtx_set(const Mtx *n) {
    switch (gx.mtxMode) {
    case 0: gx.proj = *n; CLIP_DIRTY(); break;
    case 1: gx.pos = *n; CLIP_DIRTY(); break;
    case 2: gx.pos = *n; gx.vec = *n; CLIP_DIRTY(); break;
    default: gx.tex = *n; TEX_DIRTY(); break;
    }
}

static void mtx_mult(const Mtx *n) {
    switch (gx.mtxMode) {
    case 0: mtx_mul(&gx.proj, n, &gx.proj); CLIP_DIRTY(); break;
    case 1: mtx_mul(&gx.pos, n, &gx.pos); CLIP_DIRTY(); break;
    case 2:
        mtx_mul(&gx.pos, n, &gx.pos);
        mtx_mul(&gx.vec, n, &gx.vec);
        CLIP_DIRTY();
        break;
    default: mtx_mul(&gx.tex, n, &gx.tex); TEX_DIRTY(); break;
    }
}

static void mtx_from44(Mtx *m, const u32 *p) {
    int i;
    for (i = 0; i < 16; i++) {
        m->m[i] = (s32)p[i];
    }
}

static void mtx_from43(Mtx *m, const u32 *p) {
    int r, c;
    for (r = 0; r < 4; r++) {
        for (c = 0; c < 3; c++) {
            m->m[r * 4 + c] = (s32)p[r * 3 + c];
        }
        m->m[r * 4 + 3] = (r == 3) ? 0x1000 : 0;
    }
}

static void mtx_from33(Mtx *m, const u32 *p) {
    int r, c;
    mtx_identity(m);
    for (r = 0; r < 3; r++) {
        for (c = 0; c < 3; c++) {
            m->m[r * 4 + c] = (s32)p[r * 3 + c];
        }
    }
}

/* m = Scale * m */
static void mtx_scale(Mtx *m, const u32 *p) {
    int r, c;
    for (r = 0; r < 3; r++) {
        s64 s = (s32)p[r];
        for (c = 0; c < 4; c++) {
            m->m[r * 4 + c] = (s32)(((s64)m->m[r * 4 + c] * s) >> 12);
        }
    }
}

/* m = Translate * m */
static void mtx_translate(Mtx *m, const u32 *p) {
    int c;
    for (c = 0; c < 4; c++) {
        s64 s = mac4((s32)p[0], m->m[c], (s32)p[1], m->m[4 + c], (s32)p[2], m->m[8 + c], m->m[12 + c], 4096);
        m->m[12 + c] = (s32)(s >> 12);
    }
}

static void cmd_scale(const u32 *p) {
    switch (gx.mtxMode) {
    case 0: mtx_scale(&gx.proj, p); CLIP_DIRTY(); break;
    case 1:
    case 2: mtx_scale(&gx.pos, p); CLIP_DIRTY(); break; /* vector matrix not scaled */
    default: mtx_scale(&gx.tex, p); TEX_DIRTY(); break;
    }
}

static void cmd_translate(const u32 *p) {
    switch (gx.mtxMode) {
    case 0: mtx_translate(&gx.proj, p); CLIP_DIRTY(); break;
    case 1: mtx_translate(&gx.pos, p); CLIP_DIRTY(); break;
    case 2:
        mtx_translate(&gx.pos, p);
        mtx_translate(&gx.vec, p);
        CLIP_DIRTY();
        break;
    default: mtx_translate(&gx.tex, p); TEX_DIRTY(); break;
    }
}

static void cmd_push(void) {
    switch (gx.mtxMode) {
    case 0:
        if (gx.projSP) gx.stackError = TRUE;
        gx.projStack = gx.proj;
        gx.projSP = (gx.projSP + 1) & 1;
        break;
    case 1:
    case 2:
        if (gx.posSP >= 31) gx.stackError = TRUE;
        gx.posStack[gx.posSP & 31] = gx.pos;
        gx.vecStack[gx.posSP & 31] = gx.vec;
        gx.posSP = (gx.posSP + 1) & 63;
        break;
    default:
        if (gx.texSP) gx.stackError = TRUE;
        gx.texStack = gx.tex;
        gx.texSP = (gx.texSP + 1) & 1;
        break;
    }
}

static void cmd_pop(u32 p) {
    int n = (int)(p & 63);
    if (n & 32) n -= 64;
    switch (gx.mtxMode) {
    case 0:
        if (!gx.projSP) gx.stackError = TRUE;
        gx.projSP = (gx.projSP - 1) & 1;
        gx.proj = gx.projStack;
        CLIP_DIRTY();
        break;
    case 1:
    case 2:
        gx.posSP = (gx.posSP - n) & 63;
        if (gx.posSP >= 31) gx.stackError = TRUE;
        gx.pos = gx.posStack[gx.posSP & 31];
        gx.vec = gx.vecStack[gx.posSP & 31];
        CLIP_DIRTY();
        break;
    default:
        if (!gx.texSP) gx.stackError = TRUE;
        gx.texSP = (gx.texSP - 1) & 1;
        gx.tex = gx.texStack;
        TEX_DIRTY();
        break;
    }
}

static void cmd_store(u32 p) {
    int i = (int)(p & 31);
    switch (gx.mtxMode) {
    case 0: gx.projStack = gx.proj; break;
    case 1:
    case 2:
        if (i == 31) gx.stackError = TRUE;
        gx.posStack[i] = gx.pos;
        gx.vecStack[i] = gx.vec;
        break;
    default: gx.texStack = gx.tex; break;
    }
}

static void cmd_restore(u32 p) {
    int i = (int)(p & 31);
    switch (gx.mtxMode) {
    case 0: gx.proj = gx.projStack; CLIP_DIRTY(); break;
    case 1:
    case 2:
        if (i == 31) gx.stackError = TRUE;
        gx.pos = gx.posStack[i];
        gx.vec = gx.vecStack[i];
        CLIP_DIRTY();
        break;
    default: gx.tex = gx.texStack; TEX_DIRTY(); break;
    }
}

/* ==================================================================== */
/* Vertex attributes and lighting                                       */
/* ==================================================================== */

static int tex_mode(void) {
    return (int)((gx.texParam >> 30) & 3);
}

#ifdef HW_GPU_EXTERNAL
__attribute__((noinline)) static void tex_f_build(void) {
    const s32 *m = gx.tex.m;
    const float k = 1.0f / 4096.0f;
    sTexF[0] = (float)m[0] * k;
    sTexF[1] = (float)m[1] * k;
    sTexF[2] = (float)m[4] * k;
    sTexF[3] = (float)m[5] * k;
    sTexF[4] = ((float)m[8] + (float)m[12]) * k;
    sTexF[5] = ((float)m[9] + (float)m[13]) * k;
    sTexFOk = TRUE;
}

/* gx.texCur is not updated: vertices take sTcF. */
static inline __attribute__((always_inline)) void cmd_texcoord(u32 p) {
    float s, t;
    gx.texRaw[0] = (s16)(p & 0xFFFF);
    gx.texRaw[1] = (s16)(p >> 16);
    s = (float)gx.texRaw[0];
    t = (float)gx.texRaw[1];
    if (tex_mode() == 1) {
        if (!sTexFOk) tex_f_build();
        sTcF[0] = s * sTexF[0] + t * sTexF[2] + sTexF[4];
        sTcF[1] = s * sTexF[1] + t * sTexF[3] + sTexF[5];
    } else {
        sTcF[0] = s;
        sTcF[1] = t;
    }
}
#else
static void cmd_texcoord(u32 p) {
    gx.texRaw[0] = (s16)(p & 0xFFFF);
    gx.texRaw[1] = (s16)(p >> 16);
    if (tex_mode() == 1) {
        /* (S T 1/16 1/16) * texture matrix */
        const s32 *m = gx.tex.m;
        s64 s = (s64)gx.texRaw[0] * m[0] + (s64)gx.texRaw[1] * m[4] + m[8] + m[12];
        s64 t = (s64)gx.texRaw[0] * m[1] + (s64)gx.texRaw[1] * m[5] + m[9] + m[13];
        gx.texCur[0] = (s16)(s >> 12);
        gx.texCur[1] = (s16)(t >> 12);
    } else {
        gx.texCur[0] = gx.texRaw[0];
        gx.texCur[1] = gx.texRaw[1];
    }
}
#endif

static void cmd_normal(u32 p) {
    s32 n[3], tn[3];
    int col[3], i, k;

    n[0] = sx10(p);
    n[1] = sx10(p >> 10);
    n[2] = sx10(p >> 20);

    if (tex_mode() == 2) {
        const s32 *m = gx.tex.m;
        s64 s = ((s64)n[0] * m[0] + (s64)n[1] * m[4] + (s64)n[2] * m[8]) >> 21;
        s64 t = ((s64)n[0] * m[1] + (s64)n[1] * m[5] + (s64)n[2] * m[9]) >> 21;
        gx.texCur[0] = (s16)(s + gx.texRaw[0]);
        gx.texCur[1] = (s16)(t + gx.texRaw[1]);
#ifdef HW_GPU_EXTERNAL
        sTcF[0] = (float)gx.texCur[0];
        sTcF[1] = (float)gx.texCur[1];
#endif
    }

    for (k = 0; k < 3; k++) {
        tn[k] = (s32)(((s64)n[0] * 8 * gx.vec.m[k] + (s64)n[1] * 8 * gx.vec.m[4 + k] +
                       (s64)n[2] * 8 * gx.vec.m[8 + k]) >> 12);
    }

    for (k = 0; k < 3; k++) {
        col[k] = (gx.emission >> (5 * k)) & 31;
    }
    for (i = 0; i < 4; i++) {
        const s32 *L = gx.lightDir[i], *H = gx.halfVec[i];
        s64 d;
        s32 dl, sl;
        if (!(gx.polyAttr & (1u << i))) {
            continue;
        }
        d = -(mac4(L[0], tn[0], L[1], tn[1], L[2], tn[2], 0, 0) >> 12);
        dl = (s32)(d < 0 ? 0 : (d > 0x1000 ? 0x1000 : d));
        d = -(mac4(H[0], tn[0], H[1], tn[1], H[2], tn[2], 0, 0) >> 12);
        sl = (s32)(d < 0 ? 0 : (d > 0x1000 ? 0x1000 : d));
        /* specular level 2*s^2 - 1, as 8-bit fraction */
        sl = (s32)(((s64)sl * sl) >> 11) - 0x1000;
        if (sl < 0) sl = 0;
        sl >>= 4;
        if (sl > 255) sl = 255;
        if (gx.shinTable) sl = gx.shininess[sl >> 1];
        for (k = 0; k < 3; k++) {
            int lc = (gx.lightColor[i] >> (5 * k)) & 31;
            int sc = (gx.specular >> (5 * k)) & 31;
            int dc = (gx.diffuse >> (5 * k)) & 31;
            int ac = (gx.ambient >> (5 * k)) & 31;
            col[k] += (sc * lc * sl) >> 13;
            col[k] += (int)(((s64)dc * lc * dl) >> 17);
            col[k] += (ac * lc) >> 5;
        }
    }
    for (k = 0; k < 3; k++) {
        gx.color[k] = (u8)(col[k] > 31 ? 31 : col[k]);
    }
}

static void cmd_light_vector(u32 p) {
    int i = (int)(p >> 30), k;
    s32 v[3];
    v[0] = sx10(p) * 8;
    v[1] = sx10(p >> 10) * 8;
    v[2] = sx10(p >> 20) * 8;
    for (k = 0; k < 3; k++) {
        gx.lightDir[i][k] = (s32)(((s64)v[0] * gx.vec.m[k] + (s64)v[1] * gx.vec.m[4 + k] +
                                   (s64)v[2] * gx.vec.m[8 + k]) >> 12);
    }
    /* half vector = (light + line of sight (0,0,-1)) / 2 */
    gx.halfVec[i][0] = gx.lightDir[i][0] / 2;
    gx.halfVec[i][1] = gx.lightDir[i][1] / 2;
    gx.halfVec[i][2] = (s32)(((s64)gx.lightDir[i][2] - 0x1000) / 2);
}

RT_HOTP static void set_color15(u32 c) {
    gx.color[0] = (u8)(c & 31);
    gx.color[1] = (u8)((c >> 5) & 31);
    gx.color[2] = (u8)((c >> 10) & 31);
}

/* ==================================================================== */
/* Polygon setup: culling, clipping, projection                         */
/* ==================================================================== */

/* Outcode against the view volume */
static int outcode(const CVtx *v) {
    s64 w = v->pos[3];
    int c = 0;
    if (v->pos[0] < -w) c |= 1;
    if (v->pos[0] > w) c |= 2;
    if (v->pos[1] < -w) c |= 4;
    if (v->pos[1] > w) c |= 8;
    if (v->pos[2] < -w) c |= 16;
    if (v->pos[2] > w) c |= 32;
    return c;
}

#ifndef HW_GPU_EXTERNAL
/* Orientation of the projected triangle; > 0 = counter-clockwise on screen = front. */
static double facing(const CVtx *a, const CVtx *b, const CVtx *c) {
    double ax = a->pos[0], ay = a->pos[1], aw = a->pos[3];
    double bx = b->pos[0], by = b->pos[1], bw = b->pos[3];
    double cx = c->pos[0], cy = c->pos[1], cw = c->pos[3];
    return ax * (by * cw - bw * cy) - ay * (bx * cw - bw * cx) + aw * (bx * cy - by * cx);
}


static s32 lerp_round(s32 a, s32 b, double t) {
    return (s32)((double)a + floor(((double)b - (double)a) * t + 0.5));
}

/* Point on the edge from `in` (inside) to `out` (outside) where it crosses the plane. */
static void clip_point(CVtx *o, const CVtx *in, const CVtx *out, s64 din, s64 dout, int axis, int side) {
    double t = (double)din / (double)(din - dout);
    int k;
    for (k = 0; k < 4; k++) o->pos[k] = lerp_round(in->pos[k], out->pos[k], t);
    o->pos[axis] = side > 0 ? o->pos[3] : -o->pos[3];
    for (k = 0; k < 3; k++) o->col[k] = lerp_round(in->col[k], out->col[k], t);
    for (k = 0; k < 2; k++) o->tc[k] = lerp_round(in->tc[k], out->tc[k], t);
}

/* Keeps the part where side * pos[axis] <= w. */
static int clip_plane(CVtx *dst, const CVtx *src, int n, int axis, int side) {
    int i, m = 0;
    for (i = 0; i < n && m < CLIP_BUF - 1; i++) {
        const CVtx *a = &src[i];
        const CVtx *b = &src[(i + 1) % n];
        s64 da = (s64)a->pos[3] - side * (s64)a->pos[axis];
        s64 db = (s64)b->pos[3] - side * (s64)b->pos[axis];
        if (da >= 0) cv_copy(&dst[m++], a);
        if ((da >= 0) != (db >= 0)) {
            if (da >= 0) clip_point(&dst[m++], a, b, da, db, axis, side);
            else clip_point(&dst[m++], b, a, db, da, axis, side);
        }
    }
    return m;
}

/* Clips buf (n vertices) against the planes in `planes` (outcode bits). Result in buf. */
static int clip_polygon(CVtx *buf, int n, int planes) {
    static const int kAxis[6] = {2, 2, 0, 0, 1, 1};
    static const int kSide[6] = {-1, 1, -1, 1, -1, 1};
    static const int kBit[6] = {16, 32, 1, 2, 4, 8};
    CVtx tmp[CLIP_BUF];
    int i;
    for (i = 0; i < 6 && n >= 3; i++) {
        if (planes & kBit[i]) {
            int k;
            n = clip_plane(tmp, buf, n, kAxis[i], kSide[i]);
            for (k = 0; k < n; k++) cv_copy(&buf[k], &tmp[k]);
        }
    }
    return n;
}

/* Projects through the viewport x1, y1, x2, y2, which is in tv pixels when tvVp. sub gets x and y
 * unrounded, for a hardware renderer (hw.h); NULL for none. */
static void project_vp(const CVtx *c, SVtx *s, float *sub, BOOL tvVp, int x1, int y1, int x2, int y2) {
    s64 w = c->pos[3], x = c->pos[0], y = c->pos[1], z = c->pos[2], zz;
    int bottom = tvVp ? HW_TV_H - 1 : SCR_H - 1;
    int vpW = x2 - x1 + 1;
    int vpH = y2 - y1 + 1;
    if (w <= 0) w = 1;
    if (tvVp) {
        /* The tv projection is not exact in fixed point: a vertex can land just short of a pixel
         * and be cut one too low, which costs a quad a column. A quarter pixel of bias fixes
         * that. Positions come out in render pixels (hw_tv_scale). */
        s64 sc = hw_tv_scale, k = hw_precise_geom ? sc : 1;
        s->x = ((s32)(((x + w) * vpW * 4 * k + 2 * w) / (8 * w)) + x1 * (s32)k) * (s32)(sc / k);
        s->y = ((s32)(((w - y) * vpH * 4 * k + 2 * w) / (8 * w)) + (bottom - y2) * (s32)k) * (s32)(sc / k);
    } else {
        s->x = (s32)(((x + w) * vpW) / (2 * w)) + x1;
        s->y = (s32)(((w - y) * vpH) / (2 * w)) + (bottom - y2);
    }
    if (sub && !hw_precise_geom) {
        sub[0] = (float)s->x;
        sub[1] = (float)s->y;
    } else if (sub) {
        double sc = tvVp ? (double)hw_tv_scale : 1.0, dw = (double)w;
        sub[0] = (float)((((double)x + dw) * vpW / (2.0 * dw) + x1) * sc);
        sub[1] = (float)((((dw - (double)y) * vpH / (2.0 * dw)) + (bottom - y2)) * sc);
    }
    zz = (z * 0x4000) / w + 0x3FFF;
    if (zz < 0) zz = 0;
    if (zz > 0x7FFF) zz = 0x7FFF;
    s->z = (s32)(zz * 0x200);
    s->w = (s32)w;
    s->col[0] = c->col[0];
    s->col[1] = c->col[1];
    s->col[2] = c->col[2];
    s->tc[0] = c->tc[0];
    s->tc[1] = c->tc[1];
}

static void project(const CVtx *c, SVtx *s, float *sub) {
    if (gx.tvVp) project_vp(c, s, sub, TRUE, gx.tvX1, gx.tvY1, gx.tvX2, gx.tvY2);
    else project_vp(c, s, sub, FALSE, gx.vpX1, gx.vpY1, gx.vpX2, gx.vpY2);
}

/* Polygons rejected, by reason. RH_REJECTLOG=N prints the first 300 from frame N on. */
int g_rejectCount[6];
static void note_reject(int why, const CVtx *const *in, int n, u32 attr) {
    static int shown;
    g_rejectCount[why]++;
    GXS(sGs.rej[why]++);
    extern long g_gpu3dVblanks;
    static long from = -2;
    if (from == -2) from = getenv("RH_REJECTLOG") ? atol(getenv("RH_REJECTLOG")) : -1;
    if (from >= 0 && g_gpu3dVblanks >= from && shown < 300) {
        int i;
        shown++;
        fprintf(stderr, "reject %d attr=%08X tex=%08X n=%d", why, attr, gx.texParam, n);
        for (i = 0; i < n; i++) fprintf(stderr, " | %d %d %d %d", in[i]->pos[0], in[i]->pos[1], in[i]->pos[2], in[i]->pos[3]);
        fprintf(stderr, "\n");
    }
}

/* ---- Guard band (hw_guard_band, hw.h) ----
 * A cut polygon is drawn as a fan of triangles (gpu_shared.c, PolyVerts), which maps the texture
 * of a quad whose corners are not in one plane differently from the DS's scanlines; the cut moves
 * with the camera, so ground at the frame's edge warped. A hardware renderer cuts there anyway,
 * so the sides are left to it. Still cut here: the near and far planes, a viewport smaller than
 * the frame (the backends set no scissor inside it), and polygons past GX_SIDE_GUARD. An uncut
 * polygon costs the vertex RAM of its own corners, a little less than the hardware's piece. */
#define GX_SIDE_GUARD 2048 /* viewport pixels past each edge */

/* vpW and vpH get the viewport's size, which the guard is measured in. */
static BOOL side_guard_full(BOOL vpTv, int x1, int y1, int x2, int y2, s64 *vpW, s64 *vpH) {
    int w = vpTv ? HW_TV_W + 2 * hw_tv_side : SCR_W;
    int h = vpTv ? HW_TV_H : SCR_H;
    *vpW = x2 - x1 + 1;
    *vpH = y2 - y1 + 1;
    return x1 <= 0 && y1 <= 0 && x2 >= w - 1 && y2 >= h - 1;
}

/* |x| / w <= 1 + 2 * guard / vpW, and the same in y, without dividing. */
static BOOL side_guard_vtx(const CVtx *c, s64 vpW, s64 vpH) {
    s64 w = c->pos[3], x = c->pos[0], y = c->pos[1];
    if (w <= 0) return FALSE;
    if (x < 0) x = -x;
    if (y < 0) y = -y;
    return x * vpW <= w * (vpW + 2 * GX_SIDE_GUARD) && y * vpH <= w * (vpH + 2 * GX_SIDE_GUARD);
}

/* planes: the outcode bits of the polygon's vertices. */
static BOOL side_guard_ok(BOOL vpTv, int x1, int y1, int x2, int y2, int planes) {
    s64 vpW, vpH;
    if (!hw_guard_band || hw_accel == NULL) return FALSE;
    if (planes & 0x30) return FALSE; /* the near or far plane */
    return side_guard_full(vpTv, x1, y1, x2, y2, &vpW, &vpH);
}

/* The top and bottom the cut would have left, for the manual translucent sort (SortCmp). */
static void side_guard_extent(BOOL vpTv, int *ymin, int *ymax) {
    int bottom = (vpTv ? HW_TV_H * hw_tv_scale : SCR_H) - 1;
    if (*ymin < 0) *ymin = 0;
    if (*ymax > bottom) *ymax = bottom;
}

static void emit_polygon(const CVtx *const *in, int n, BOOL strip) {
    PolyList *pl = sLists[gx.build];
    u32 attr = gx.polyAttr;
    CVtx buf[CLIP_BUF];
    SVtx *sv;
    Poly *pp;
    double area = 0.0;
    BOOL front, prevOk = gx.stripPrevOk, clipped = FALSE;
    int i, cnt, ocAnd = 0x3F, ocOr = 0, cost, xmin, xmax, ymin, ymax;
    s32 wmin;

    gx.stripPrevOk = FALSE;
    GXS(sGs.polyIn++);
    if (hw_interp) ip_record(pl, in, n);
    if (pl->npoly >= POLY_MAX) {
        GXS(sGs.rej[5]++);
        gx.dispStatus |= D3_OVERFLOW;
        return;
    }

    for (i = 1; i + 1 < n; i++) area += facing(in[0], in[i], in[i + 1]);
    if (area > 0.0) {
        if (!(attr & PA_FRONT)) { note_reject(0, in, n, attr); return; }
        front = TRUE;
    } else if (area < 0.0) {
        if (!(attr & PA_BACK)) { note_reject(1, in, n, attr); return; }
        front = FALSE;
    } else {
        /* a line segment is drawn whatever the front/back flags say */
        front = TRUE;
    }

    for (i = 0; i < n; i++) {
        int oc = outcode(in[i]);
        ocAnd &= oc;
        ocOr |= oc;
    }
    if (ocAnd) { note_reject(2, in, n, attr); return; }
    if ((ocOr & 32) && !(attr & PA_FAR_CLIP)) { note_reject(3, in, n, attr); return; }

    cnt = n;
    if (ocOr) {
        BOOL vpTv = gx.tvVp;
        int x1 = vpTv ? gx.tvX1 : gx.vpX1, y1 = vpTv ? gx.tvY1 : gx.vpY1;
        int x2 = vpTv ? gx.tvX2 : gx.vpX2, y2 = vpTv ? gx.tvY2 : gx.vpY2;
        s64 vpW, vpH;
        BOOL guard = side_guard_ok(vpTv, x1, y1, x2, y2, ocOr);
        if (guard) {
            side_guard_full(vpTv, x1, y1, x2, y2, &vpW, &vpH);
            for (i = 0; i < n; i++) {
                if (!side_guard_vtx(in[i], vpW, vpH)) { guard = FALSE; break; }
            }
        }
        if (!guard) {
            for (i = 0; i < n; i++) cv_copy(&buf[i], in[i]);
            cnt = clip_polygon(buf, n, ocOr);
            if (cnt < 3) { note_reject(4, in, n, attr); return; }
            if (cnt > POLY_VTX_MAX) cnt = POLY_VTX_MAX;
            clipped = TRUE;
        }
    }

    cost = (strip && prevOk && !ocOr) ? (gx.primType == 2 ? 1 : 2) : cnt;
    if (pl->vram + cost > VRAM_VTX_MAX || pl->nvtx + cnt > GPU3D_VTX_MAX) {
        gx.dispStatus |= D3_OVERFLOW;
        return;
    }

    sv = &pl->vtx[pl->nvtx];
    xmin = ymin = 0x7FFFFFFF;
    xmax = ymax = -0x7FFFFFFF;
    wmin = 0x7FFFFFFF;
    if (!hw_accel) pl->subOk = FALSE;
    for (i = 0; i < cnt; i++) {
        project(clipped ? &buf[i] : in[i], &sv[i], pl->subOk ? pl->sub[pl->nvtx + i] : NULL);
        if (sv[i].x < xmin) xmin = sv[i].x;
        if (sv[i].x > xmax) xmax = sv[i].x;
        if (sv[i].y < ymin) ymin = sv[i].y;
        if (sv[i].y > ymax) ymax = sv[i].y;
        if (sv[i].w < wmin) wmin = sv[i].w;
    }
    /* 1-dot polygons beyond DISP_1DOT_DEPTH */
    if (xmin == xmax && ymin == ymax && !(attr & PA_1DOT) && wmin > (s32)((gx.dot1Depth & 0x7FFF) << 9)) {
        return;
    }

    GXS(gxs_poly(attr, gx.texParam));
    pp = &pl->poly[pl->npoly++];
    pp->attr = attr;
    pp->tex = gx.texParam;
    pp->pltt = gx.pltt;
    pp->v0 = pl->nvtx;
    pp->nv = (u8)cnt;
    pp->front = (u8)front;
    pp->tvVp = (u8)(gx.tvVp ? hw_tv_scale : 0);
    if (ocOr && !clipped) side_guard_extent(gx.tvVp, &ymin, &ymax);
    pp->ymin = (s16)(ymin < -1000 ? -1000 : ymin);
    pp->ymax = (s16)(ymax > 1000 ? 1000 : ymax);
    pl->nvtx += cnt;
    pl->vram += cost;
    gx.stripPrevOk = !ocOr;
}

static void prim_add(const CVtx *v) {
    CVtx *b = gx.prim;
    u32 *k = sPrimKey, *e = sEmitKey;
    const CVtx *p[4];
    switch (gx.primType) {
    case 0: /* separate triangles */
        k[gx.primCount] = sVtxKey;
        cv_copy(&b[gx.primCount++], v);
        if (gx.primCount == 3) {
            p[0] = &b[0]; p[1] = &b[1]; p[2] = &b[2];
            e[0] = k[0]; e[1] = k[1]; e[2] = k[2];
            emit_polygon(p, 3, FALSE);
            gx.primCount = 0;
        }
        break;
    case 1: /* separate quads */
        k[gx.primCount] = sVtxKey;
        cv_copy(&b[gx.primCount++], v);
        if (gx.primCount == 4) {
            p[0] = &b[0]; p[1] = &b[1]; p[2] = &b[2]; p[3] = &b[3];
            e[0] = k[0]; e[1] = k[1]; e[2] = k[2]; e[3] = k[3];
            emit_polygon(p, 4, FALSE);
            gx.primCount = 0;
        }
        break;
    case 2: /* triangle strip */
        if (gx.primCount < 2) {
            k[gx.primCount] = sVtxKey;
            cv_copy(&b[gx.primCount++], v);
            break;
        }
        if (gx.stripOdd) {
            p[0] = &b[1]; p[1] = &b[0];
            e[0] = k[1]; e[1] = k[0];
        } else {
            p[0] = &b[0]; p[1] = &b[1];
            e[0] = k[0]; e[1] = k[1];
        }
        p[2] = v;
        e[2] = sVtxKey;
        emit_polygon(p, 3, TRUE);
        cv_copy(&b[0], &b[1]);
        cv_copy(&b[1], v);
        k[0] = k[1];
        k[1] = sVtxKey;
        gx.stripOdd = !gx.stripOdd;
        break;
    default: /* quad strip: v0 v1 v3 v2, then v2 v3 v5 v4, ... */
        if (gx.primCount < 3) {
            k[gx.primCount] = sVtxKey;
            cv_copy(&b[gx.primCount++], v);
            break;
        }
        p[0] = &b[0]; p[1] = &b[1]; p[2] = v; p[3] = &b[2];
        e[0] = k[0]; e[1] = k[1]; e[2] = sVtxKey; e[3] = k[2];
        emit_polygon(p, 4, TRUE);
        cv_copy(&b[0], &b[2]);
        cv_copy(&b[1], v);
        k[0] = k[2];
        k[1] = sVtxKey;
        gx.primCount = 2;
        break;
    }
}

static void vertex_submit(void) {
    CVtx v;
    const s32 *m;
    s32 x = gx.vtx[0], y = gx.vtx[1], z = gx.vtx[2];
    int k;

    if (!gx.inBegin) return;
    if (hw_interp) sVtxKey = ((u32)(u16)x * 0x9E3779B1u) ^ ((u32)(u16)y * 0x85EBCA77u) ^ ((u32)(u16)z * 0xC2B2AE3Du);
    if (hw_precise_geom) {
        gp_vertex(v.pos);
    } else {
        update_clip();
        m = gx.clip.m;
        for (k = 0; k < 4; k++) {
            v.pos[k] = (s32)(((s64)x * m[k] + (s64)y * m[4 + k] + (s64)z * m[8 + k] + (s64)m[12 + k] * 4096) >> 12);
        }
    }
    for (k = 0; k < 3; k++) v.col[k] = exp6(gx.color[k]) << 4;
    if (tex_mode() == 3) {
        const s32 *t = gx.tex.m;
        v.tc[0] = (s16)((((s64)x * t[0] + (s64)y * t[4] + (s64)z * t[8]) >> 24) + gx.texRaw[0]);
        v.tc[1] = (s16)((((s64)x * t[1] + (s64)y * t[5] + (s64)z * t[9]) >> 24) + gx.texRaw[1]);
    } else {
        v.tc[0] = gx.texCur[0];
        v.tc[1] = gx.texCur[1];
    }
    prim_add(&v);
}
#define vertex_submit_in vertex_submit
#define VP_DIRTY() ((void)0)

#else /* HW_GPU_EXTERNAL */

/* Vertex pipeline for an external renderer, in single precision. Nothing here goes back to the
 * game. The polygons come out as HwVtx (hw.h). */
typedef struct GVtx {
    float c[4];          /* clip x, y, z, w (20.12) */
    float s, t;          /* texture coordinates (12.4) */
    u32 rgb;             /* 8-bit color */
    int oc;              /* outcode */
    float x, y, iw, d;   /* set by project_f: screen position, 1/w, depth */
} GVtx;

/* The primitive being assembled. The pointers rotate instead of the vertices being copied. */
RT_HOTDATA static GVtx sGV[4];
RT_HOTDATA static GVtx *sGP[4] = { &sGV[0], &sGV[1], &sGV[2], &sGV[3] };

static u8 sC8[32], sA8[32]; /* 5-bit color (through the DS's 6 bits) and alpha to 8 bits */
static float sTexInv[8];    /* 1 / (16 x texture size), from 12.4 coordinates to 0-1 */

static void ext_tables(void) {
    int i;
    for (i = 0; i < 32; i++) {
        sC8[i] = (u8)(exp6(i) * 255 / 63);
        sA8[i] = (u8)(i * 255 / 31);
    }
    for (i = 0; i < 8; i++) sTexInv[i] = 1.0f / (float)(16 << (3 + i));
}

/* The viewport as constants of the projection */
RT_HOTDATA static struct {
    BOOL ok;
    int scale;
    float ax, bx, ox, ay, by, oy;
    float q, iq, qb; /* positions kept to 1/q of a pixel: x = (s32)(p * q + qb) * iq */
    BOOL full; /* the viewport covers the whole screen */
} sVp;

__attribute__((noinline)) static void vp_build(void) {
    int x1, x2, y1, y2, bottom, sc;
    float bias;
    BOOL fine;
    x1 = gx.tvVp ? gx.tvX1 : gx.vpX1;
    x2 = gx.tvVp ? gx.tvX2 : gx.vpX2;
    y1 = gx.tvVp ? gx.tvY1 : gx.vpY1;
    y2 = gx.tvVp ? gx.tvY2 : gx.vpY2;
    bottom = gx.tvVp ? HW_TV_H - 1 : SCR_H - 1;
    sc = gx.tvVp ? hw_tv_scale : 1;
    /* At 1x a vertex goes on a whole pixel as on hardware, with project_vp's bias. At a higher
     * scale it is rounded to an eighth of a pixel, since whole ones are too coarse for smooth
     * motion. Whole tv pixels still land exactly. */
    fine = gx.tvVp && hw_tv_scale > 1;
    bias = gx.tvVp && !fine ? 0.25f : 0.0f;
    sVp.q = fine ? 8.0f : 1.0f;
    sVp.iq = fine ? 0.125f : 1.0f;
    sVp.qb = fine ? 0.5f : 0.0f;
    sVp.ax = 0.5f * (float)((x2 - x1 + 1) * sc);
    sVp.bx = sVp.ax + bias;
    sVp.ox = (float)(x1 * sc);
    sVp.ay = 0.5f * (float)((y2 - y1 + 1) * sc);
    sVp.by = sVp.ay + bias;
    sVp.oy = (float)((bottom - y2) * sc);
    sVp.scale = hw_tv_scale;
    sVp.full = x1 == 0 && y1 == 0 && x2 == (gx.tvVp ? HW_TV_W : SCR_W) - 1 && y2 == (gx.tvVp ? HW_TV_H : SCR_H) - 1;
    sVp.ok = TRUE;
}
#define VP_DIRTY() (sVp.ok = FALSE)

static inline void vp_check(void) {
    if (!sVp.ok || sVp.scale != hw_tv_scale) vp_build();
}

/* Inside the view volume (|x|, |y|, |z| <= w) the pixel values are not negative. At 320x240 the
 * conversion to s32 therefore truncates to whole pixels, as the integer division in project_vp
 * does. At higher scales it rounds to an eighth of a pixel (vp_build). */
RT_HOTP static inline void project_f(GVtx *v) {
    float w = v->c[3], iw, d;
    if (!(w >= 1.0f)) w = 1.0f;
    iw = 1.0f / w;
    v->iw = iw;
    v->x = (float)(s32)((v->c[0] * iw * sVp.ax + sVp.bx) * sVp.q + sVp.qb) * sVp.iq + sVp.ox;
    v->y = (float)(s32)((sVp.by - v->c[1] * iw * sVp.ay) * sVp.q + sVp.qb) * sVp.iq + sVp.oy;
    d = v->c[2] * iw * 16384.0f + 16383.0f;
    v->d = d < 0.0f ? 0.0f : d > 32767.0f ? 32767.0f : d;
}

static float facing_f(const GVtx *a, const GVtx *b, const GVtx *c) {
    float ax = a->c[0], ay = a->c[1], aw = a->c[3];
    float bx = b->c[0], by = b->c[1], bw = b->c[3];
    float cx = c->c[0], cy = c->c[1], cw = c->c[3];
    return ax * (by * cw - bw * cy) - ay * (bx * cw - bw * cx) + aw * (bx * cy - by * cx);
}

static void clip_point_f(GVtx *o, const GVtx *in, const GVtx *out, float din, float dout, int axis, int side) {
    float t = din / (din - dout);
    int k;
    for (k = 0; k < 4; k++) o->c[k] = in->c[k] + (out->c[k] - in->c[k]) * t;
    o->c[axis] = side > 0 ? o->c[3] : -o->c[3];
    o->s = in->s + (out->s - in->s) * t;
    o->t = in->t + (out->t - in->t) * t;
    o->rgb = 0;
    for (k = 0; k < 24; k += 8) {
        float a = (float)((in->rgb >> k) & 255), b = (float)((out->rgb >> k) & 255);
        o->rgb |= (u32)(a + (b - a) * t + 0.5f) << k;
    }
    o->oc = 0;
}

/* Keeps the part where side * c[axis] <= w */
static int clip_plane_f(GVtx *dst, const GVtx *src, int n, int axis, int side) {
    int i, m = 0;
    for (i = 0; i < n && m < CLIP_BUF - 1; i++) {
        const GVtx *a = &src[i];
        const GVtx *b = &src[(i + 1) % n];
        float da = a->c[3] - (float)side * a->c[axis];
        float db = b->c[3] - (float)side * b->c[axis];
        if (da >= 0.0f) dst[m++] = *a;
        if ((da >= 0.0f) != (db >= 0.0f)) {
            if (da >= 0.0f) clip_point_f(&dst[m++], a, b, da, db, axis, side);
            else clip_point_f(&dst[m++], b, a, db, da, axis, side);
        }
    }
    return m;
}

/* Clips the polygon in buf against the planes, using buf and tmp in turn. Returns the one holding
 * the result and sets *n to its vertex count. */
static GVtx *clip_polygon_f(GVtx *buf, GVtx *tmp, int *n, int planes) {
    static const int kAxis[6] = {2, 2, 0, 0, 1, 1};
    static const int kSide[6] = {-1, 1, -1, 1, -1, 1};
    static const int kBit[6] = {16, 32, 1, 2, 4, 8};
    GVtx *src = buf, *dst = tmp, *t;
    int i;
    for (i = 0; i < 6 && *n >= 3; i++) {
        if (planes & kBit[i]) {
            *n = clip_plane_f(dst, src, *n, kAxis[i], kSide[i]);
            t = src;
            src = dst;
            dst = t;
        }
    }
    return src;
}

int g_rejectCount[6];

/* GPU3D_SIDES_BY_RENDERER: with a full-screen viewport, polygons that cross the left, right, top
 * or bottom are not clipped, because the PowerVR does that (pvr_gpu.c, draw_3d). Still clipped:
 * the near and far sides, and anything more than GX_GUARD pixels out. */
#ifdef _arch_dreamcast
#define GPU3D_SIDES_BY_RENDERER
#endif
#ifdef GPU3D_SIDES_BY_RENDERER
#define GX_GUARD 1024.0f
/* Projects the vertices of in[] that are outside the view. FALSE when the polygon must be cut here.
 * The caller has checked the viewport. */
__attribute__((noinline)) static BOOL sides_project(const GVtx *const *in, int n) {
    float xa, xb, ya, yb;
    int i;
    xa = sVp.ox - GX_GUARD;
    xb = sVp.ox + 2.0f * sVp.ax + GX_GUARD;
    ya = sVp.oy - GX_GUARD;
    yb = sVp.oy + 2.0f * sVp.ay + GX_GUARD;
    for (i = 0; i < n; i++) {
        GVtx *g = (GVtx *)in[i]; /* not projected yet while it is outside */
        if (!g->oc) continue;
        project_f(g);
        if (!(g->x >= xa && g->x <= xb && g->y >= ya && g->y <= yb)) return FALSE;
    }
    return TRUE;
}
#endif

/* Clips and projects a polygon that crosses the view's sides. Kept out of emit_polygon_f because it
 * is rare. Returns the vertices and sets *cnt (under 3: nothing left). */
__attribute__((noinline)) static GVtx *emit_clipped_f(GVtx *buf, GVtx *tmp, const GVtx *const *in, int n, int *cnt,
                                                      int planes) {
    GVtx *cv;
    int i;
    for (i = 0; i < n; i++) buf[i] = *in[i];
    cv = clip_polygon_f(buf, tmp, cnt, planes);
    if (*cnt < 3) return cv;
    if (*cnt > POLY_VTX_MAX) *cnt = POLY_VTX_MAX;
    vp_check();
    for (i = 0; i < *cnt; i++) project_f(&cv[i]);
    return cv;
}

#ifdef GPU3D_SIDES_BY_RENDERER
/* emit_clipped_f, but leaves the cut at the screen's edges to the renderer where possible. Then it
 * sets *whole and returns NULL, and the polygon goes out as it is in in[], all projected. */
__attribute__((noinline)) static GVtx *emit_cut_f(GVtx *buf, GVtx *tmp, const GVtx *const *in, int n, int *cnt,
                                                  int planes, BOOL *whole) {
    vp_check();
    if (sVp.full && !(planes & 0x30) && sides_project(in, n)) {
        *whole = TRUE;
        return NULL;
    }
    return emit_clipped_f(buf, tmp, in, n, cnt, planes);
}
#endif

RT_HOT static void emit_polygon_f(const GVtx *const *in, int n, BOOL strip) {
    PolyList *pl = sLists[gx.build];
    u32 attr = gx.polyAttr, abits;
    GVtx buf[CLIP_BUF], tmp[CLIP_BUF], *cv;
    const GVtx *vp[CLIP_BUF];
    HwVtx *sv;
    Poly *pp;
    float area = 0.0f, iu, iv, x0, y0, x1, y1, wmin, wmax;
    BOOL front, prevOk = gx.stripPrevOk, whole = FALSE;
    int i, cnt, ocAnd = 0x3F, ocOr = 0, cost;

    gx.stripPrevOk = FALSE;
    if (pl->npoly >= POLY_MAX) {
        gx.dispStatus |= D3_OVERFLOW;
        return;
    }

    /* before the facing test, which costs more */
    for (i = 0; i < n; i++) {
        ocAnd &= in[i]->oc;
        ocOr |= in[i]->oc;
    }
    if (ocAnd) { g_rejectCount[2]++; return; }
    if ((ocOr & 32) && !(attr & PA_FAR_CLIP)) { g_rejectCount[3]++; return; }

    for (i = 1; i + 1 < n; i++) area += facing_f(in[0], in[i], in[i + 1]);
    if (area > 0.0f) {
        if (!(attr & PA_FRONT)) { g_rejectCount[0]++; return; }
        front = TRUE;
    } else if (area < 0.0f) {
        if (!(attr & PA_BACK)) { g_rejectCount[1]++; return; }
        front = FALSE;
    } else {
        front = TRUE; /* a line segment is drawn whatever the front/back flags say */
    }

    cnt = n;
    if (ocOr) {
#ifdef GPU3D_SIDES_BY_RENDERER
        cv = emit_cut_f(buf, tmp, in, n, &cnt, ocOr, &whole);
#else
        cv = emit_clipped_f(buf, tmp, in, n, &cnt, ocOr);
#endif
        if (cnt < 3) { g_rejectCount[4]++; return; }
        for (i = 0; i < cnt; i++) vp[i] = cv ? &cv[i] : in[i];
    } else {
        for (i = 0; i < n; i++) vp[i] = in[i];
    }

    cost = (strip && prevOk && !ocOr) ? (gx.primType == 2 ? 1 : 2) : cnt;
    if (pl->vram + cost > VRAM_VTX_MAX || pl->nvtx + cnt > GPU3D_VTX_MAX) {
        gx.dispStatus |= D3_OVERFLOW;
        return;
    }

    iu = sTexInv[(gx.texParam >> 20) & 7];
    iv = sTexInv[(gx.texParam >> 23) & 7];
    abits = (u32)sA8[(attr >> 16) & 31] << 24;
    sv = &pl->vtx[pl->nvtx];
    x0 = y0 = wmin = 1e30f;
    x1 = y1 = wmax = -1e30f;
    for (i = 0; i < cnt; i++) {
        /* stored in strip order (HW_STRIP_POS): 0, 1, n-1, 2, n-2... */
        const GVtx *g = vp[i];
        HwVtx *o = &sv[HW_STRIP_POS(i, cnt)];
        float w = g->c[3];
        o->x = g->x;
        o->y = g->y;
        o->u = g->s * iu;
        o->v = g->t * iv;
        *(u32 *)&o->z = *(const u32 *)&g->iw; /* as words: mov.l has a displacement, fmov has not */
        o->argb = abits | g->rgb;
        *(u32 *)&o->d = *(const u32 *)&g->d;
        if (g->x < x0) x0 = g->x;
        if (g->x > x1) x1 = g->x;
        if (g->y < y0) y0 = g->y;
        if (g->y > y1) y1 = g->y;
        if (w < wmin) wmin = w;
        if (w > wmax) wmax = w;
    }
    /* 1-dot polygons beyond DISP_1DOT_DEPTH. Within a pixel, as scaled positions have eighths. */
    if (x1 - x0 < 1.0f && y1 - y0 < 1.0f && !(attr & PA_1DOT) && wmin > (float)((gx.dot1Depth & 0x7FFF) << 9)) return;

    pp = &pl->poly[pl->npoly++];
    pp->attr = attr;
    pp->tex = gx.texParam;
    pp->pltt = gx.pltt;
    pp->v0 = pl->nvtx;
    pp->nv = (u8)cnt;
    pp->front = (u8)front;
    pp->tvVp = (u8)(gx.tvVp ? hw_tv_scale : 0);
    if (sDepGen != sClipGen || sDepList != pl || !pl->ncls) dep_class(pl);
    pp->cls = sDepCls;
    if (whole) { /* the rows it would have after the cut, which order the translucent polygons */
        float ya = sVp.oy, yb = sVp.oy + 2.0f * sVp.ay;
        pp->ymin = (s16)(s32)(y0 < ya ? ya : y0);
        pp->ymax = (s16)(s32)(y1 > yb ? yb : y1);
    } else {
        pp->ymin = (s16)(y0 < -1000.0f ? -1000 : (s32)y0);
        pp->ymax = (s16)(y1 > 1000.0f ? 1000 : (s32)y1);
    }
    pp->x0 = x0;
    pp->y0 = y0;
    pp->x1 = x1;
    pp->y1 = y1;
    if (wmin < pl->wmin) pl->wmin = wmin;
    if (wmax > pl->wmax) pl->wmax = wmax;
    pl->nvtx += cnt;
    pl->vram += cost;
    gx.stripPrevOk = !ocOr;
}

/* Drops a polygon wholly outside one side of the view without entering emit_polygon_f. With a full
 * list it goes there anyway, to set the overflow flag. */
RT_HOTP static inline void emit_or_drop(const GVtx *const *in, int n, BOOL strip) {
    int oc = in[0]->oc & in[1]->oc & in[2]->oc & (n == 4 ? in[3]->oc : 0x3F);
    if (oc && sLists[gx.build]->npoly < POLY_MAX) {
        gx.stripPrevOk = FALSE;
        g_rejectCount[2]++;
        return;
    }
    emit_polygon_f(in, n, strip);
}

/* The new vertex is already in the slot vertex_submit_in picked. */
static inline __attribute__((always_inline)) void prim_add_f(void) {
    GVtx **b = sGP, *t;
    const GVtx *p[4];
    switch (gx.primType) {
    case 0: /* separate triangles */
        if (++gx.primCount == 3) {
            p[0] = b[0]; p[1] = b[1]; p[2] = b[2];
            emit_or_drop(p, 3, FALSE);
            gx.primCount = 0;
        }
        break;
    case 1: /* separate quads */
        if (++gx.primCount == 4) {
            p[0] = b[0]; p[1] = b[1]; p[2] = b[2]; p[3] = b[3];
            emit_or_drop(p, 4, FALSE);
            gx.primCount = 0;
        }
        break;
    case 2: /* triangle strip */
        if (gx.primCount < 2) {
            gx.primCount++;
            break;
        }
        if (gx.stripOdd) {
            p[0] = b[1]; p[1] = b[0];
        } else {
            p[0] = b[0]; p[1] = b[1];
        }
        p[2] = b[2];
        emit_or_drop(p, 3, TRUE);
        t = b[0]; b[0] = b[1]; b[1] = b[2]; b[2] = t;
        gx.stripOdd = !gx.stripOdd;
        break;
    default: /* quad strip: v0 v1 v3 v2, then v2 v3 v5 v4, ... */
        if (gx.primCount < 3) {
            gx.primCount++;
            break;
        }
        p[0] = b[0]; p[1] = b[1]; p[2] = b[3]; p[3] = b[2];
        emit_or_drop(p, 4, TRUE);
        t = b[0]; b[0] = b[2]; b[2] = t;
        t = b[1]; b[1] = b[3]; b[3] = t;
        gx.primCount = 2;
        break;
    }
}

/* Outcode and, inside the view, the screen position of a vertex whose clip position is set */
RT_HOTP static inline void vertex_finish_f(GVtx *v) {
    float w = v->c[3];
    int oc = 0;
    if (v->c[0] < -w) oc |= 1;
    if (v->c[0] > w) oc |= 2;
    if (v->c[1] < -w) oc |= 4;
    if (v->c[1] > w) oc |= 8;
    if (v->c[2] < -w) oc |= 16;
    if (v->c[2] > w) oc |= 32;
    v->oc = oc;
    if (!oc) {
        vp_check();
        project_f(v);
    }
}

/* Texture coordinates from the vertex position (texture matrix mode 3) */
__attribute__((noinline)) static void vertex_texcoord3_f(GVtx *v) {
    const s32 *t = gx.tex.m;
    s32 x = gx.vtx[0], y = gx.vtx[1], z = gx.vtx[2];
    v->s = (float)(s16)((((s64)x * t[0] + (s64)y * t[4] + (s64)z * t[8]) >> 24) + gx.texRaw[0]);
    v->t = (float)(s16)((((s64)x * t[1] + (s64)y * t[5] + (s64)z * t[9]) >> 24) + gx.texRaw[1]);
}

static inline __attribute__((always_inline)) void vertex_submit_in(void) {
    GVtx *v;
    float fx, fy, fz;
    int slot;

    if (!gx.inBegin) return;
    update_clip_f();
    if (sAllOut) return;
    slot = gx.primCount < (gx.primType == 2 ? 2 : 3) ? gx.primCount : (gx.primType == 2 ? 2 : 3);
    v = sGP[slot];
    fx = (float)gx.vtx[0];
    fy = (float)gx.vtx[1];
    fz = (float)gx.vtx[2];
#ifdef GPU3D_FTRV
    xmtrx_apply(fx, fy, fz, v->c);
#else
    {
        const float *f = sClipF;
        v->c[0] = fx * f[0] + fy * f[4] + fz * f[8] + f[12];
        v->c[1] = fx * f[1] + fy * f[5] + fz * f[9] + f[13];
        v->c[2] = fx * f[2] + fy * f[6] + fz * f[10] + f[14];
        v->c[3] = fx * f[3] + fy * f[7] + fz * f[11] + f[15];
    }
#endif
    v->rgb = ((u32)sC8[gx.color[0]] << 16) | ((u32)sC8[gx.color[1]] << 8) | sC8[gx.color[2]];
    if (tex_mode() == 3) {
        vertex_texcoord3_f(v);
    } else { /* as words, as in emit_polygon_f */
        ((u32 *)&v->s)[0] = ((const u32 *)sTcF)[0];
        ((u32 *)&v->s)[1] = ((const u32 *)sTcF)[1];
    }
    vertex_finish_f(v);
    prim_add_f();
}
RT_HOTP static void vertex_submit(void) { vertex_submit_in(); }

/* Takes over gx.prim, where a snapshot from the PC build has the primitive being assembled. */
static void prim_from_state(void) {
    int i, k;
    for (i = 0; i < 4; i++) {
        const CVtx *c = &gx.prim[i];
        GVtx *v = &sGV[i];
        sGP[i] = v;
        for (k = 0; k < 4; k++) v->c[k] = (float)c->pos[k];
        v->s = (float)c->tc[0];
        v->t = (float)c->tc[1];
        v->rgb = 0;
        for (k = 0; k < 3; k++) {
            int c6 = c->col[k] >> 4;
            c6 = c6 < 0 ? 0 : c6 > 63 ? 63 : c6;
            v->rgb |= (u32)(c6 * 255 / 63) << (16 - 8 * k);
        }
        vertex_finish_f(v);
    }
}
#endif

/* ==================================================================== */
/* Tests (BOX_TEST, POS_TEST, VEC_TEST)                                 */
/* ==================================================================== */

static void transform_point(s32 x, s32 y, s32 z, s32 *out) {
    const s32 *m;
    int k;
    update_clip();
    m = gx.clip.m;
    for (k = 0; k < 4; k++) {
        out[k] = (s32)(((s64)x * m[k] + (s64)y * m[4 + k] + (s64)z * m[8 + k] + (s64)m[12 + k] * 4096) >> 12);
    }
}

static void cmd_box_test(const u32 *p) {
    s32 x = (s16)(p[0] & 0xFFFF), y = (s16)(p[0] >> 16);
    s32 z = (s16)(p[1] & 0xFFFF), w = (s16)(p[1] >> 16);
    s32 h = (s16)(p[2] & 0xFFFF), d = (s16)(p[2] >> 16);
    int i, ocAnd = 0x3F;
    for (i = 0; i < 8; i++) {
        CVtx v;
        transform_point(x + ((i & 1) ? w : 0), y + ((i & 2) ? h : 0), z + ((i & 4) ? d : 0), v.pos);
        ocAnd &= outcode(&v);
    }
    /* Conservative: outside only when all corners are beyond the same plane. */
    gx.boxResult = ocAnd == 0;
}

static void cmd_pos_test(const u32 *p) {
    gx.vtx[0] = (s16)(p[0] & 0xFFFF);
    gx.vtx[1] = (s16)(p[0] >> 16);
    gx.vtx[2] = (s16)(p[1] & 0xFFFF);
    transform_point(gx.vtx[0], gx.vtx[1], gx.vtx[2], gx.posResult);
}

static void cmd_vec_test(u32 p) {
    s32 v[3];
    int k;
    v[0] = sx10(p) * 8;
    v[1] = sx10(p >> 10) * 8;
    v[2] = sx10(p >> 20) * 8;
    for (k = 0; k < 3; k++) {
        s64 s = (s64)v[0] * gx.vec.m[k] + (s64)v[1] * gx.vec.m[4 + k] + (s64)v[2] * gx.vec.m[8 + k];
        gx.vecResult[k] = (s16)(s >> 12);
    }
}

/* ==================================================================== */
/* Command dispatch                                                     */
/* ==================================================================== */

/* Parameter count + 1 of each command; 0 = undefined */
static const u8 kParams1[256] = {
    [0x00] = 1, [0x11] = 1, [0x15] = 1, [0x41] = 1,
    [0x10] = 2, [0x12] = 2, [0x13] = 2, [0x14] = 2,
    [0x16] = 17, [0x18] = 17, [0x17] = 13, [0x19] = 13, [0x1A] = 10, [0x1B] = 4, [0x1C] = 4,
    [0x20] = 2, [0x21] = 2, [0x22] = 2, [0x23] = 3,
    [0x24] = 2, [0x25] = 2, [0x26] = 2, [0x27] = 2, [0x28] = 2, [0x29] = 2, [0x2A] = 2, [0x2B] = 2,
    [0x30] = 2, [0x31] = 2, [0x32] = 2, [0x33] = 2, [0x34] = 33,
    [0x40] = 2, [0x50] = 2, [0x60] = 2,
    [0x70] = 4, [0x71] = 3, [0x72] = 2,
};

/* Parameter count, or -1 for an undefined command. */
static int cmd_params(u8 cmd) {
    return (int)kParams1[cmd] - 1;
}

static void reset_list(PolyList *pl) {
    pl->npoly = 0;
    pl->nvtx = 0;
    pl->vram = 0;
    pl->tv = 0;
#ifdef HW_GPU_EXTERNAL
    pl->wmin = 1e30f;
    pl->wmax = -1e30f;
    pl->ncls = 0;
#else
    pl->subOk = TRUE;
    pl->nip = 0;
    pl->ipAll = hw_interp != 0;
#endif
}

/* On the first frame after a switch to the tv screen, the world was already projected for the
 * other screen. Scale those polygons to the screen the list is shown on. A list from a save
 * state made at another hw_tv_scale is fitted the same way. */
static int vp_units(int tvVp) {
    return tvVp ? 5 * tvVp : 4; /* 256 DS pixels : 320 tv pixels x scale */
}

/* Some polygons of the list being built may be projected for another screen than the current
 * viewport's, so the swap has to check each one (fit_viewport). */
static BOOL sVpMixed = TRUE;

static void fit_viewport(PolyList *pl) {
    int want = pl->tv ? hw_tv_scale : 0;
    int i, j;
#ifndef HW_GPU_EXTERNAL
    int side;
#endif
    for (i = 0; i < pl->npoly; i++) {
        Poly *pp = &pl->poly[i];
        int num = vp_units(want), den = vp_units(pp->tvVp);
        if (pp->tvVp == want) continue;
#ifdef HW_GPU_EXTERNAL
        {
            float k = (float)num / (float)den;
            for (j = 0; j < pp->nv; j++) {
                SVtx *v = &pl->vtx[pp->v0 + j];
                v->x *= k;
                v->y *= k;
            }
            pp->x0 *= k;
            pp->y0 *= k;
            pp->x1 *= k;
            pp->y1 *= k;
        }
#else
        /* a DS polygon goes in the middle 320 columns of a wide tv frame */
        side = want && !pp->tvVp ? HW_TV_SIDE(pl->tv) * want : 0;
        for (j = 0; j < pp->nv; j++) {
            SVtx *v = &pl->vtx[pp->v0 + j];
            v->x = v->x * num / den + side;
            v->y = v->y * num / den;
            if (pl->subOk) {
                pl->sub[pp->v0 + j][0] = pl->sub[pp->v0 + j][0] * (float)num / (float)den + (float)side;
                pl->sub[pp->v0 + j][1] = pl->sub[pp->v0 + j][1] * (float)num / (float)den;
            }
            if (sIpPrevOut) {
                sIpPrevOut[pp->v0 + j][0] = sIpPrevOut[pp->v0 + j][0] * (float)num / (float)den + (float)side;
                sIpPrevOut[pp->v0 + j][1] = sIpPrevOut[pp->v0 + j][1] * (float)num / (float)den;
            }
        }
#endif
        pp->ymin = (s16)(pp->ymin * num / den);
        pp->ymax = (s16)(pp->ymax * num / den);
        pp->tvVp = (u8)want;
    }
}

static void cmd_swap(u32 p) {
    /* The tv screen request goes with the list, and each frame asks again. A frame that drew
     * nothing and asked for nothing (a load under a fade) stays on the tv screen if the last one
     * was there. So does one frame that drew something, because a scene's first frame can come
     * before its tasks ask. */
    {
        static u32 last;
        static BOOL drawn; /* that one frame has been used since the last request */
        if (gx.tvScreen) {
            drawn = FALSE;
        } else if (last && (sLists[gx.build]->npoly == 0 || !drawn)) {
            if (sLists[gx.build]->npoly) drawn = TRUE;
            gx.tvScreen = last & ~(u32)(HW_TV_DUAL | HW_TV_LAYER1);
        }
        last = gx.tvScreen;
    }
    sLists[gx.build]->tv = gx.tvScreen;
    {
        static int scale;
        if (sVpMixed || scale != hw_tv_scale || (gx.tvVp ? hw_tv_scale : 0) != (gx.tvScreen ? hw_tv_scale : 0))
            fit_viewport(sLists[gx.build]);
        scale = hw_tv_scale;
        sVpMixed = FALSE; /* the next list starts empty */
    }
    if (!gx.tvScreen) gx.tvVp = FALSE;
    VP_DIRTY();
    gx.tvScreen = 0;
    gx.pending = gx.build;
    gx.swapParam = p & 3;
    gx.swapPending = TRUE;
    gx.build ^= 1;
    if (sRenderFrom == gx.build) {
        if (sRenderPending) render_list_own();
        else sRenderFrom = -1;
    }
    reset_list(sLists[gx.build]);
    gx.primCount = 0;
    gx.stripOdd = FALSE;
    gx.stripPrevOk = FALSE;
}

#ifndef HW_GPU_EXTERNAL
/* ==================================================================== */
/* Precise geometry (hw.h, hw_precise_geom)                             */
/* ==================================================================== */

/* A matrix in double precision, in the DS's layout (row vector times matrix), 1.0 = 0x1000 */
typedef struct {
    double m[16];
} MtxD;

/* Unrounded copies of the position and projection matrices and their stacks; clip is their product.
 * Rebuilt from gx when !ok (after a reset or a state load). */
static struct {
    MtxD proj, pos, clip, projStack, posStack[32];
    BOOL clipDirty, ok;
} gp;

/* The last cameras MTX_LookAt made: the eye in world units and the unrounded rotation (the matrix's
 * first three rows) */
#define GP_LOOKATS 4
static struct {
    double eye[3], r[9];
} sLookAt[GP_LOOKATS];
static int sLookAtN, sLookAtNext;

static void mtxd_from(MtxD *d, const Mtx *m) {
    int i;
    for (i = 0; i < 16; i++) d->m[i] = m->m[i] / 4096.0;
}

/* r = a * b */
static void mtxd_mul(MtxD *r, const MtxD *a, const MtxD *b) {
    MtxD t;
    int i, j;
    for (i = 0; i < 4; i++)
        for (j = 0; j < 4; j++)
            t.m[i * 4 + j] = a->m[i * 4] * b->m[j] + a->m[i * 4 + 1] * b->m[4 + j] + a->m[i * 4 + 2] * b->m[8 + j] +
                             a->m[i * 4 + 3] * b->m[12 + j];
    *r = t;
}

static void gp_sync(void) {
    int i;
    mtxd_from(&gp.proj, &gx.proj);
    mtxd_from(&gp.pos, &gx.pos);
    mtxd_from(&gp.projStack, &gx.projStack);
    for (i = 0; i < 32; i++) mtxd_from(&gp.posStack[i], &gx.posStack[i]);
    gp.clipDirty = TRUE;
    gp.ok = TRUE;
}

void hw_mtx_lookat(const s32 eye[3], const s32 up[3], const s32 target[3]) {
    /* As NitroSDK's MTX_LookAt: look = normalize(eye - target), right = normalize(up x look), up' =
     * look x right. The columns are right, up' and look; the last row is -eye dotted with each. */
    double e[3], u[3], l[3], r[3], v[3], n;
    int i;
    for (i = 0; i < 3; i++) {
        e[i] = eye[i] / 4096.0;
        u[i] = up[i] / 4096.0;
        l[i] = e[i] - target[i] / 4096.0;
    }
    n = sqrt(l[0] * l[0] + l[1] * l[1] + l[2] * l[2]);
    if (n == 0.0) return;
    for (i = 0; i < 3; i++) l[i] /= n;
    r[0] = u[1] * l[2] - u[2] * l[1];
    r[1] = u[2] * l[0] - u[0] * l[2];
    r[2] = u[0] * l[1] - u[1] * l[0];
    n = sqrt(r[0] * r[0] + r[1] * r[1] + r[2] * r[2]);
    if (n == 0.0) return;
    for (i = 0; i < 3; i++) r[i] /= n;
    v[0] = l[1] * r[2] - l[2] * r[1];
    v[1] = l[2] * r[0] - l[0] * r[2];
    v[2] = l[0] * r[1] - l[1] * r[0];
    for (i = 0; i < 3; i++) {
        sLookAt[sLookAtNext].eye[i] = e[i];
        sLookAt[sLookAtNext].r[i * 3 + 0] = r[i];
        sLookAt[sLookAtNext].r[i * 3 + 1] = v[i];
        sLookAt[sLookAtNext].r[i * 3 + 2] = l[i];
    }
    sLookAtNext = (sLookAtNext + 1) % GP_LOOKATS;
    if (sLookAtN < GP_LOOKATS) sLookAtN++;
}

/* Converts a 4x3 matrix's 12 words. If they are a rounded MTX_LookAt camera, d gets the
 * unrounded one: each rotation term within 4 units, and the last row within 4 units of the eye's
 * dot products. Several frames of a slow camera can pass, so the closest is taken. */
static void gp_from43(MtxD *d, const u32 *p) {
    int k, i, c, best = -1;
    double bestErr = 0.0;
    memset(d, 0, sizeof *d);
    for (k = 0; k < sLookAtN; k++) {
        const double *e = sLookAt[k].eye, *r = sLookAt[k].r;
        double err = 0.0;
        for (i = 0; i < 9; i++) {
            double x = (s32)p[i] - r[i] * 4096.0;
            if (fabs(x) > 4.0) break;
            err += x * x;
        }
        if (i < 9) continue;
        for (c = 0; c < 3; c++) {
            double t = -(e[0] * (s32)p[c] + e[1] * (s32)p[3 + c] + e[2] * (s32)p[6 + c]);
            if (fabs((s32)p[9 + c] - t) > 4.0) break;
        }
        if (c < 3) continue;
        if (best < 0 || err < bestErr) {
            best = k;
            bestErr = err;
        }
    }
    if (best >= 0) {
        const double *e = sLookAt[best].eye, *r = sLookAt[best].r;
        for (i = 0; i < 3; i++)
            for (c = 0; c < 3; c++) d->m[i * 4 + c] = r[i * 3 + c];
        for (c = 0; c < 3; c++) d->m[12 + c] = -(e[0] * r[c] + e[1] * r[3 + c] + e[2] * r[6 + c]);
        d->m[15] = 1.0;
        return;
    }
    for (i = 0; i < 4; i++)
        for (c = 0; c < 3; c++) d->m[i * 4 + c] = (s32)p[i * 3 + c] / 4096.0;
    d->m[15] = 1.0;
}

/* Repeats a matrix command (0x11-0x1C) on the precise copy, after gx_exec_rest ran it on gx. */
static void gp_cmd(u8 cmd, const u32 *p) {
    MtxD n, *t;
    int i, r, c;
    if (!gp.ok) {
        gp_sync(); /* gx already has this command */
        return;
    }
    t = gx.mtxMode == 0 ? &gp.proj : gx.mtxMode == 3 ? NULL : &gp.pos;
    if (t == NULL) return; /* the texture matrix stays the DS's */
    switch (cmd) {
    case 0x11: /* push */
        if (gx.mtxMode == 0) gp.projStack = gp.proj;
        else gp.posStack[(gx.posSP - 1) & 31] = gp.pos;
        return;
    case 0x12: /* pop */
        *t = gx.mtxMode == 0 ? gp.projStack : gp.posStack[gx.posSP & 31];
        break;
    case 0x13: /* store */
        if (gx.mtxMode == 0) gp.projStack = gp.proj;
        else gp.posStack[p[0] & 31] = gp.pos;
        return;
    case 0x14: /* restore */
        *t = gx.mtxMode == 0 ? gp.projStack : gp.posStack[p[0] & 31];
        break;
    case 0x15:
        memset(t, 0, sizeof *t);
        t->m[0] = t->m[5] = t->m[10] = t->m[15] = 1.0;
        break;
    case 0x16:
    case 0x18:
        for (i = 0; i < 16; i++) n.m[i] = (s32)p[i] / 4096.0;
        if (cmd == 0x16) *t = n;
        else mtxd_mul(t, &n, t);
        break;
    case 0x17:
    case 0x19:
        gp_from43(&n, p);
        if (cmd == 0x17) *t = n;
        else mtxd_mul(t, &n, t);
        break;
    case 0x1A:
        memset(&n, 0, sizeof n);
        for (r = 0; r < 3; r++)
            for (c = 0; c < 3; c++) n.m[r * 4 + c] = (s32)p[r * 3 + c] / 4096.0;
        n.m[15] = 1.0;
        mtxd_mul(t, &n, t);
        break;
    case 0x1B: /* m = Scale * m */
        for (r = 0; r < 3; r++)
            for (c = 0; c < 4; c++) t->m[r * 4 + c] *= (s32)p[r] / 4096.0;
        break;
    case 0x1C: /* m = Translate * m */
        for (c = 0; c < 4; c++)
            t->m[12 + c] += ((s32)p[0] * t->m[c] + (s32)p[1] * t->m[4 + c] + (s32)p[2] * t->m[8 + c]) / 4096.0;
        break;
    default:
        return;
    }
    gp.clipDirty = TRUE;
}

/* A vertex's clip position, in the units of vertex_submit, from the precise matrices */
static void gp_vertex(s32 *pos) {
    double x = gx.vtx[0] / 4096.0, y = gx.vtx[1] / 4096.0, z = gx.vtx[2] / 4096.0;
    const double *m;
    int k;
    if (!gp.ok) gp_sync();
    if (gp.clipDirty) {
        mtxd_mul(&gp.clip, &gp.pos, &gp.proj);
        gp.clipDirty = FALSE;
    }
    m = gp.clip.m;
    for (k = 0; k < 4; k++) {
        double v = (x * m[k] + y * m[4 + k] + z * m[8 + k] + m[12 + k]) * 4096.0;
        pos[k] = v >= 2147483647.0 ? 0x7FFFFFFF : v <= -2147483648.0 ? (s32)0x80000000 : (s32)floor(v + 0.5);
    }
}
#endif

#ifndef HW_GPU_EXTERNAL
/* Frame interpolation: the clip-space position of the model's origin under the matrix as loaded
 * or multiplied, before translating or scaling. A character's cells share it, so it tells how a
 * cell moved when its picture changed (ip_match). */
static void ip_anchor(void) {
    const s32 *a = gx.pos.m, *q = gx.proj.m;
    int k;
    for (k = 0; k < 4; k++) {
        s64 v = (s64)a[12] * q[k] + (s64)a[13] * q[4 + k] + (s64)a[14] * q[8 + k] + (s64)a[15] * q[12 + k];
        sIpAnchor[k] = (s32)(v >> 12);
    }
}
#define IP_ANCHOR() (hw_interp && gx.mtxMode != 3 ? ip_anchor() : (void)0)
#else
#define IP_ANCHOR() ((void)0)
#endif

/* The commands gx_exec does not handle itself */
HW_NOINLINE static void gx_exec_rest(u8 cmd, const u32 *p) {
    Mtx m;
    int i;
    switch (cmd) {
    case 0x10: gx.mtxMode = (int)(p[0] & 3); break;
    case 0x11: cmd_push(); break;
    case 0x12: cmd_pop(p[0]); IP_ANCHOR(); break;
    case 0x13: cmd_store(p[0]); break;
    case 0x14: cmd_restore(p[0]); IP_ANCHOR(); break;
    case 0x15: mtx_identity(&m); mtx_set(&m); IP_ANCHOR(); break;
    case 0x16: mtx_from44(&m, p); mtx_set(&m); IP_ANCHOR(); break;
    case 0x17: mtx_from43(&m, p); mtx_set(&m); IP_ANCHOR(); break;
    case 0x18: mtx_from44(&m, p); mtx_mult(&m); IP_ANCHOR(); break;
    case 0x19: mtx_from43(&m, p); mtx_mult(&m); IP_ANCHOR(); break;
    case 0x1A: mtx_from33(&m, p); mtx_mult(&m); IP_ANCHOR(); break;
    case 0x1B: cmd_scale(p); break;
    case 0x1C: cmd_translate(p); break;
    case 0x21: cmd_normal(p[0]); break;
    case 0x30:
        gx.diffuse = (u16)(p[0] & 0x7FFF);
        gx.ambient = (u16)((p[0] >> 16) & 0x7FFF);
        if (p[0] & 0x8000) set_color15(gx.diffuse);
        break;
    case 0x31:
        gx.specular = (u16)(p[0] & 0x7FFF);
        gx.emission = (u16)((p[0] >> 16) & 0x7FFF);
        gx.shinTable = (p[0] >> 15) & 1;
        break;
    case 0x32: cmd_light_vector(p[0]); break;
    case 0x33: gx.lightColor[p[0] >> 30] = (u16)(p[0] & 0x7FFF); break;
    case 0x34:
        for (i = 0; i < 128; i++) {
            gx.shininess[i] = (u8)(p[i >> 2] >> ((i & 3) * 8));
        }
        break;
    case 0x50: cmd_swap(p[0]); break;
    case 0x60:
        gx.vpX1 = (int)(p[0] & 0xFF);
        gx.vpY1 = (int)((p[0] >> 8) & 0xFF);
        gx.vpX2 = (int)((p[0] >> 16) & 0xFF);
        gx.vpY2 = (int)((p[0] >> 24) & 0xFF);
        VP_DIRTY();
        break;
    case 0x70: cmd_box_test(p); break;
    case 0x71: cmd_pos_test(p); break;
    case 0x72: cmd_vec_test(p[0]); break;
    default: break;
    }
#ifndef HW_GPU_EXTERNAL
    if (cmd >= 0x11 && cmd <= 0x1C) gp_cmd(cmd, p);
#endif
}

#ifdef RT_NATIVE_CHECK
/* Hook of port/rt/native_check.c, called for each command. If it returns nonzero, the command is
 * not done. */
int (*gpu3d_exec_tap)(u8 cmd, const u32 *p, int n);
#endif
/* Runs a command with its parameters. Primitive commands are handled here and the rest in
 * gx_exec_rest, whose size and stack frame would slow the vertex path (RT_HOT). */
RT_HOT static void gx_exec(u8 cmd, const u32 *p) {
#ifdef RT_NATIVE_CHECK
    if (RT_UNLIKELY(gpu3d_exec_tap != NULL) && gpu3d_exec_tap(cmd, p, cmd_params(cmd))) return;
#endif
    GXS(sGs.cmd[cmd]++; if (cmd == 0x50) { sGs.swaps++; sGs.swapSort += p[0] & 1; sGs.swapW += (p[0] >> 1) & 1; });
    switch (cmd) {
    case 0x20: set_color15(p[0]); break;
    case 0x22: cmd_texcoord(p[0]); break;
    case 0x23:
        gx.vtx[0] = (s16)(p[0] & 0xFFFF);
        gx.vtx[1] = (s16)(p[0] >> 16);
        gx.vtx[2] = (s16)(p[1] & 0xFFFF);
        vertex_submit();
        break;
    case 0x24:
        gx.vtx[0] = (s16)(sx10(p[0]) * 64);
        gx.vtx[1] = (s16)(sx10(p[0] >> 10) * 64);
        gx.vtx[2] = (s16)(sx10(p[0] >> 20) * 64);
        vertex_submit();
        break;
    case 0x25:
        gx.vtx[0] = (s16)(p[0] & 0xFFFF);
        gx.vtx[1] = (s16)(p[0] >> 16);
        vertex_submit();
        break;
    case 0x26:
        gx.vtx[0] = (s16)(p[0] & 0xFFFF);
        gx.vtx[2] = (s16)(p[0] >> 16);
        vertex_submit();
        break;
    case 0x27:
        gx.vtx[1] = (s16)(p[0] & 0xFFFF);
        gx.vtx[2] = (s16)(p[0] >> 16);
        vertex_submit();
        break;
    case 0x28:
        /* VTX_DIFF: the 10-bit offsets are added in 4.12 units as they are */
        gx.vtx[0] = (s16)(gx.vtx[0] + sx10(p[0]));
        gx.vtx[1] = (s16)(gx.vtx[1] + sx10(p[0] >> 10));
        gx.vtx[2] = (s16)(gx.vtx[2] + sx10(p[0] >> 20));
        vertex_submit();
        break;
    case 0x29: gx.polyAttrNext = p[0]; break;
    case 0x2A: gx.texParam = p[0]; break;
    case 0x2B: gx.pltt = p[0] & 0x1FFF; break;
    case 0x40:
        gx.polyAttr = gx.polyAttrNext;
        gx.primType = (int)(p[0] & 3);
        gx.primCount = 0;
        gx.stripOdd = FALSE;
        gx.stripPrevOk = FALSE;
        gx.inBegin = TRUE;
        break;
    case 0x41: break; /* END_VTXS has no effect */
    default: gx_exec_rest(cmd, p); break;
    }
}

/* Runs the zero-parameter commands at the front of the packed word and stops at the
 * first command that needs parameters. */
RT_HOTP static void fifo_advance(void) {
    while (gx.packLeft > 0) {
        u8 cmd = (u8)(gx.packCmds & 0xFF);
        int n = cmd_params(cmd);
        gx.packCmds >>= 8;
        gx.packLeft--;
        if (n <= 0) {
            if (n == 0) gx_exec(cmd, gx.fifoParam);
            continue;
        }
        gx.fifoCmd = cmd;
        gx.fifoNeed = n;
        gx.fifoHave = 0;
        return;
    }
}

RT_HOTP static void fifo_write(u32 v) {
    if (gx.fifoHave < gx.fifoNeed) {
        gx.fifoParam[gx.fifoHave++] = v;
        if (gx.fifoHave == gx.fifoNeed) {
            gx.fifoNeed = gx.fifoHave = 0;
            gx_exec(gx.fifoCmd, gx.fifoParam);
            fifo_advance();
        }
        return;
    }
    gx.packCmds = v;
    gx.packLeft = 4;
    fifo_advance();
}

RT_HOT static void port_write(u8 cmd, u32 v) {
    int n = cmd_params(cmd);
    if (n < 0) return;
    if (n == 0) {
        gx_exec(cmd, gx.portParam);
        return;
    }
    if (gx.portCmd != cmd || gx.portHave >= gx.portNeed) {
        gx.portCmd = cmd;
        gx.portNeed = n;
        gx.portHave = 0;
    }
    gx.portParam[gx.portHave++] = v;
    if (gx.portHave == gx.portNeed) {
        gx.portHave = gx.portNeed = 0;
        gx_exec(cmd, gx.portParam);
    }
}

RT_HOT static void fifo_irq_check(void) {
    /* The FIFO is always empty here, so both conditions (less than half full, empty) hold. */
    if (gx.irqMode == 1 || gx.irqMode == 2) {
        hw_irq_raise(HW_ARM9, IRQ_GXFIFO);
    }
}

#ifdef HW_GPU_EXTERNAL
/* ==================================================================== */
/* Display list replay */
/* ==================================================================== */

/*
 * The game sends the same display lists every frame. A list of at least DL_MIN words that comes a
 * second time with the same checksum is decoded into vertices and commands, and replayed from that
 * until its words change.
 *
 * A run is DL_OP_RUN | flags, the vertex count, the position, color and texture coordinates it
 * leaves (3 words: gx.vtx, a 15-bit color, TEXCOORD's word), then 5 words a vertex: x, y, z as
 * floats, the 8-bit color, TEXCOORD's word. A command is DL_OP_CMD | cmd << 8 and the offset of its
 * parameters in the list.
 */
#ifndef DL_MIN
#define DL_MIN 12
#endif
#ifndef DL_SLOTS
#define DL_SLOTS 1024 /* a power of two */
#endif
#define DL_POOL (48 * 1024) /* words */
#define DL_OP_CMD 1
#define DL_OP_RUN 2
#define DL_OP_END 3
#define DL_COLOR_IN 0x100 /* the run's vertices use the color from before the list */
#define DL_TEX_IN 0x200   /* they use the texture coordinates from before the list */
#define DL_POS 0x400      /* the run leaves a position */
#define DL_COLOR 0x800    /* the run leaves a color */
#define DL_TEX 0x1000     /* the run leaves texture coordinates */

/*
 * After a run's vertices there is a bounding box for every DL_CH of them: center, half extents and
 * |center| + extents (DL_BOX floats). It includes the two vertices before the chunk, because strips
 * reach back two. Chunks outside the view are skipped.
 *
 * The last box covers the whole run and is tested first (dl_box_kind).
 */
#define DL_CH 12 /* a multiple of 3: a chunk of separate triangles starts a triangle */
#define DL_BOX 9
static inline u32 dl_nch(u32 nv) {
    return (nv + DL_CH - 1) / DL_CH;
}
/* Words taken by a run's boxes: one per chunk and one for the whole run */
static inline u32 dl_box_words(u32 nv) {
    return nv ? (dl_nch(nv) + 1) * DL_BOX : 0;
}

typedef struct {
    const u32 *src;
    u32 n, sumA, sumB;
    u32 *ops; /* NULL: not decoded */
    BOOL no;  /* not replayable: it has normals, or a position relative to one before the list */
} DlEntry;
static DlEntry sDl[DL_SLOTS];
static inline u32 dl_slot(const u32 *w, u32 n) {
    return (((u32)(uintptr_t)w >> 2) ^ n) & (DL_SLOTS - 1);
}
#ifdef GPU3D_DL_STATS
static u32 sDlReplayed;
#endif
static u32 sDlPool[DL_POOL];
static u32 sDlUsed;

static void dl_flush(void) {
    memset(sDl, 0, sizeof sDl);
    sDlUsed = 0;
}

static void dl_sum(const u32 *w, u32 n, u32 *pa, u32 *pb) {
    u32 a = n, b = 0, i = 0;
    for (; i + 8 <= n; i += 8) {
        a += w[i]; b += a; a += w[i + 1]; b += a; a += w[i + 2]; b += a; a += w[i + 3]; b += a;
        a += w[i + 4]; b += a; a += w[i + 5]; b += a; a += w[i + 6]; b += a; a += w[i + 7]; b += a;
    }
    for (; i < n; i++) {
        a += w[i];
        b += a;
    }
    *pa = a;
    *pb = b;
}

static inline u32 f2u(float f) {
    union { float f; u32 u; } x;
    x.f = f;
    return x.u;
}

static inline float u2f(u32 u) {
    union { float f; u32 u; } x;
    x.u = u;
    return x.f;
}

/* Writes the run's boxes at *po. FALSE: no room. */
static BOOL dl_boxes(const u32 *run, u32 **po, const u32 *end) {
    u32 nv = run[1], nch = dl_nch(nv), k, j, d;
    u32 *o = *po;
    if (o + dl_box_words(nv) > end) return FALSE;
    /* the last one (k == nch) is the whole run's */
    for (k = 0; k < (nv ? nch + 1 : 0); k++, o += DL_BOX) {
        u32 lo = k * DL_CH >= 2 ? k * DL_CH - 2 : 0, hi = (k + 1) * DL_CH < nv ? (k + 1) * DL_CH : nv;
        if (k == nch) lo = 0, hi = nv;
        float mn[3], mx[3];
        for (d = 0; d < 3; d++) mn[d] = mx[d] = u2f(run[5 + lo * 5 + d]);
        for (j = lo + 1; j < hi; j++) {
            for (d = 0; d < 3; d++) {
                float v = u2f(run[5 + j * 5 + d]);
                if (v < mn[d]) mn[d] = v;
                if (v > mx[d]) mx[d] = v;
            }
        }
        for (d = 0; d < 3; d++) {
            float c = 0.5f * (mn[d] + mx[d]), e = 0.5f * (mx[d] - mn[d]);
            o[d] = f2u(c);
            o[3 + d] = f2u(e);
            o[6 + d] = f2u((c < 0.0f ? -c : c) + e);
        }
    }
    *po = o;
    return TRUE;
}

/* Decodes the list into the pool, as gpu3d_fifo_words would from a command boundary. Returns NULL
 * if there is no room (*full set) or the list is not replayable. */
static u32 *dl_compile(const u32 *w, u32 n, BOOL *full) {
    u32 *o0 = sDlPool + sDlUsed, *o = o0, *end = sDlPool + DL_POOL, *run = NULL;
    BOOL posK = FALSE, colK = FALSE, texK = FALSE;
    s16 vx = 0, vy = 0, vz = 0;
    u32 col15 = 0, rgb = 0, tc = 0, k = 0;

    *full = FALSE;
#define DL_ROOM(m) do { if (o + (m) > end) { *full = TRUE; return NULL; } } while (0)
#define DL_CLOSE() do { if (run) { \
        run[0] |= (posK ? DL_POS : 0) | (colK ? DL_COLOR : 0) | (texK ? DL_TEX : 0); \
        run[2] = (u16)vx | (u32)(u16)vy << 16; \
        run[3] = (u16)vz | col15 << 16; \
        run[4] = tc; \
        if (!dl_boxes(run, &o, end)) { *full = TRUE; return NULL; } \
        run = NULL; } } while (0)
#define DL_OPEN() do { DL_ROOM(5); run = o; o += 5; \
        run[0] = DL_OP_RUN | (colK ? 0 : DL_COLOR_IN) | (texK ? 0 : DL_TEX_IN); run[1] = 0; } while (0)
    while (k < n) {
        u32 pack = w[k++];
        while (pack) {
            u8 cmd = (u8)pack;
            const u32 *p = &w[k];
            int np = cmd_params(cmd);
            pack >>= 8;
            if (np < 0) continue;
            if (k + (u32)np > n) return NULL;
            k += (u32)np;
            if (cmd == 0x20 || (cmd >= 0x22 && cmd <= 0x28)) {
                if (!run) DL_OPEN();
                if (cmd == 0x20) {
                    if ((run[0] & DL_COLOR_IN) && run[1]) { DL_CLOSE(); DL_OPEN(); }
                    col15 = p[0] & 0x7FFF;
                    rgb = ((u32)sC8[col15 & 31] << 16) | ((u32)sC8[(col15 >> 5) & 31] << 8) | sC8[col15 >> 10];
                    colK = TRUE;
                    run[0] &= ~(u32)DL_COLOR_IN;
                    continue;
                }
                if (cmd == 0x22) {
                    if ((run[0] & DL_TEX_IN) && run[1]) { DL_CLOSE(); DL_OPEN(); }
                    tc = p[0];
                    texK = TRUE;
                    run[0] &= ~(u32)DL_TEX_IN;
                    continue;
                }
                switch (cmd) {
                case 0x23: vx = (s16)(p[0] & 0xFFFF); vy = (s16)(p[0] >> 16); vz = (s16)(p[1] & 0xFFFF); break;
                case 0x24:
                    vx = (s16)(sx10(p[0]) * 64);
                    vy = (s16)(sx10(p[0] >> 10) * 64);
                    vz = (s16)(sx10(p[0] >> 20) * 64);
                    break;
                case 0x25: if (!posK) return NULL; vx = (s16)(p[0] & 0xFFFF); vy = (s16)(p[0] >> 16); break;
                case 0x26: if (!posK) return NULL; vx = (s16)(p[0] & 0xFFFF); vz = (s16)(p[0] >> 16); break;
                case 0x27: if (!posK) return NULL; vy = (s16)(p[0] & 0xFFFF); vz = (s16)(p[0] >> 16); break;
                default:
                    if (!posK) return NULL;
                    vx = (s16)(vx + sx10(p[0]));
                    vy = (s16)(vy + sx10(p[0] >> 10));
                    vz = (s16)(vz + sx10(p[0] >> 20));
                    break;
                }
                posK = TRUE;
                DL_ROOM(5);
                o[0] = f2u((float)vx);
                o[1] = f2u((float)vy);
                o[2] = f2u((float)vz);
                o[3] = rgb;
                o[4] = tc;
                o += 5;
                run[1]++;
                continue;
            }
            if (cmd == 0x21) return NULL; /* lighting */
            DL_CLOSE();
            if (np == 0 && (cmd == 0x00 || cmd == 0x41)) continue; /* no effect */
            if (cmd == 0x71) { /* POS_TEST sets the position */
                vx = (s16)(p[0] & 0xFFFF);
                vy = (s16)(p[0] >> 16);
                vz = (s16)(p[1] & 0xFFFF);
                posK = TRUE;
            }
            if (cmd == 0x30 && (p[0] & 0x8000)) { /* the diffuse color becomes the vertex color */
                col15 = p[0] & 0x7FFF;
                rgb = ((u32)sC8[col15 & 31] << 16) | ((u32)sC8[(col15 >> 5) & 31] << 8) | sC8[col15 >> 10];
                colK = TRUE;
            }
            DL_ROOM(2);
            o[0] = DL_OP_CMD | (u32)cmd << 8;
            o[1] = (u32)(p - w);
            o += 2;
        }
    }
    DL_CLOSE();
    DL_ROOM(1);
    *o++ = DL_OP_END;
    sDlUsed = (u32)(o - sDlPool);
    return o0;
#undef DL_ROOM
#undef DL_CLOSE
#undef DL_OPEN
}

/* a > b as 0 or 1, without the branch gcc makes for a float compare */
static inline __attribute__((always_inline)) int dl_gt(float a, float b) {
#ifdef GPU3D_FTRV
    int r;
    __asm__("fcmp/gt %2,%1\n\tmovt %0" : "=r"(r) : "f"(a), "f"(b) : "t");
    return r;
#else
    return a > b;
#endif
}

/* vertex_finish_f with a branchless outcode. The caller has checked the viewport. */
static inline __attribute__((always_inline)) void dl_finish(GVtx *v) {
    float x = v->c[0], y = v->c[1], z = v->c[2], w = v->c[3], nw = -w;
    int oc = dl_gt(nw, x) | dl_gt(x, w) << 1 | dl_gt(nw, y) << 2 | dl_gt(y, w) << 3 | dl_gt(nw, z) << 4 |
             dl_gt(z, w) << 5;
    v->oc = oc;
    if (!oc) project_f(v);
}

/* The view's six sides from the clip matrix. A vertex is outside one when w - x, w + x, w - y... is
 * negative, i.e. R . (x y z 1) < 0. Each side holds R, then |R| (8 floats). */
static float sPlanes[48];
static u32 sPlanesGen = ~0u;
__attribute__((noinline)) static void dl_planes(void) {
    const float *f = sClipF;
    float *P = sPlanes;
    int a, s, i;
    sPlanesGen = sClipGen;
    for (a = 0; a < 3; a++) {
        for (s = 1; s >= -1; s -= 2, P += 8) {
            for (i = 0; i < 4; i++) {
                P[i] = f[4 * i + 3] - (float)s * f[4 * i + a];
                P[4 + i] = P[i] < 0.0f ? -P[i] : P[i];
            }
        }
    }
}

/* Whether a chunk's box lies outside one side: its largest R . p is negative by a margin far above
 * the rounding of the vertices' clip positions, so every vertex has that outcode bit. */
static inline __attribute__((always_inline)) int dl_box_out(const float *P, const u32 *box) {
    float b[DL_BOX];
    int out = 0, k;
    for (k = 0; k < DL_BOX; k++) b[k] = u2f(box[k]);
#pragma GCC unroll 6
    for (k = 0; k < 6; k++, P += 8) {
        float g = P[0] * b[0] + P[1] * b[1] + P[2] * b[2] + P[3] + P[4] * b[3] + P[5] * b[4] + P[6] * b[5];
        float s = P[4] * b[6] + P[5] * b[7] + P[6] * b[8] + P[7];
        out |= dl_gt(0.0f, g + s * (1.0f / 1024.0f));
    }
    return out;
}

#if defined(GPU3D_DL_CHECK) || defined(GPU3D_DL_STATS)
static u32 sDlSkipped; /* vertices skipped by the boxes */
static u32 sDlVerts, sDlRuns, sDlSmall;
#define DL_SKIPPED(m) (sDlSkipped += (m))
#else
#define DL_SKIPPED(m) ((void)0)
#endif

/* Classifies a run's box: 1 outside one side, so every chunk is; 2 inside all six by the same
 * margin, so no vertex has an outcode bit; 0 otherwise */
static inline __attribute__((always_inline)) int dl_box_kind(const float *P, const u32 *box) {
    float b[DL_BOX];
    int out = 0, in = 1, k;
    for (k = 0; k < DL_BOX; k++) b[k] = u2f(box[k]);
#pragma GCC unroll 6
    for (k = 0; k < 6; k++, P += 8) {
        float g = P[0] * b[0] + P[1] * b[1] + P[2] * b[2] + P[3];
        float e = P[4] * b[3] + P[5] * b[4] + P[6] * b[5];
        float s = (P[4] * b[6] + P[5] * b[7] + P[6] * b[8] + P[7]) * (1.0f / 1024.0f);
        out |= dl_gt(0.0f, g + e + s);
        in &= dl_gt(g - e, s);
    }
    return out ? 1 : in ? 2 : 0;
}

static const u8 kMod3[24] = /* DL_CH is 24 at most */ { 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2, 0, 1, 2 };

/* The inputs of a run's vertices */
typedef struct {
    /* Texture coordinates: s * a0 + t * a2 + a4, s * a1 + t * a3 + a5. With DL_TEX_IN, a4 and a5
     * are the ones from before the list and the rest is 0. */
    float a0, a1, a2, a3, a4, a5;
    /* inMask set (DL_COLOR_IN): rgbIn, the color from before the list, replaces the record's */
    u32 rgbIn, inMask;
    const u32 *rec, *box;
    u32 nv;
    int cull; /* chunks outside the view may be skipped */
    int kind; /* dl_box_kind of the run's box, 0 if not tested */
} DlRun;

/* RT_DL: the replay loops, in a section of their own (.sub6), with one function per kind of
 * primitive. A single function for all kinds would not fit the instruction cache. */
#if defined(_arch_dreamcast) && !defined(RT_NO_HOT)
#define RT_DL __attribute__((section(".sub6"), noinline))
#else
#define RT_DL __attribute__((noinline))
#endif

#define DL_VERTEX_OF(v, d) do { \
        GVtx *v_ = (v); \
        float s_ = (float)(s16)(rec[4] & 0xFFFF), t_ = (float)(s16)(rec[4] >> 16); \
        xmtrx_apply(u2f(rec[0]), u2f(rec[1]), u2f(rec[2]), v_->c); \
        v_->rgb = rec[3] ^ ((rec[3] ^ (d)->rgbIn) & (d)->inMask); \
        v_->s = s_ * (d)->a0 + t_ * (d)->a2 + (d)->a4; \
        v_->t = s_ * (d)->a1 + t_ * (d)->a3 + (d)->a5; \
        dl_finish(v_); \
        rec += 5; \
    } while (0)

/* A vertex made outside the main loops: a strip's first two, and those a skipped chunk leaves in
 * the slots */
RT_DL static const u32 *dl_vertex(GVtx *v, const u32 *rec, const DlRun *d) {
    DL_VERTEX_OF(v, d);
    return rec;
}

RT_DL static int dl_chunk_out(const u32 *box) {
    return dl_box_out(sPlanes, box);
}

/* Each kind of primitive has its own loop, doing what prim_add_f does, to save branches. dl_run has
 * checked the viewport. With a full list nothing is skipped, so that the overflow flag is set. */
#define DL_VERTEX(v) DL_VERTEX_OF(v, d)
#define DL_VERTEX_FN(v) (rec = dl_vertex(v, rec, d))
#define DL_OUT(bx) (kind ? kind == 1 : dl_chunk_out(bx))
#define DL_LOCALS \
    GVtx **b = sGP; \
    const u32 *rec = d->rec, *box = d->box; \
    const PolyList *pl = sLists[gx.build]; \
    u32 nv = d->nv, i = 0, k, end; \
    int cull = d->cull, kind = d->kind

RT_DL static void dl_strip(const DlRun *d) { /* triangle strips */
    DL_LOCALS;
    /* A chunk's box covers the two vertices before it, except for the run's first chunk when the
     * strip continues from before the run. */
    u32 first = gx.primCount == 0 ? 2 : DL_CH;
    for (; i < nv && gx.primCount < 2; i++) {
        DL_VERTEX_FN(b[gx.primCount]);
        gx.primCount++;
    }
    for (k = 0; i < nv; k++, box += DL_BOX) {
        end = (k + 1) * DL_CH < nv ? (k + 1) * DL_CH : nv;
        /* The chunk is outside: drop its triangles, but rotate the slots and the winding as they
         * would have, and make the last three vertices, which stay in the slots. */
        if (cull && end - i >= 3 && (i == k * DL_CH ? k > 0 : i == first) && pl->npoly < POLY_MAX && DL_OUT(box)) {
            u32 q = end - i - 3, j;
            GVtx *t;
            DL_SKIPPED(end - i);
            for (j = kMod3[q]; j > 0; j--) {
                t = b[0]; b[0] = b[1]; b[1] = b[2]; b[2] = t;
            }
            gx.stripOdd ^= (int)(q & 1);
            rec += q * 5;
            for (j = 0; j < 3; j++) {
                DL_VERTEX_FN(b[2]);
                t = b[0]; b[0] = b[1]; b[1] = b[2]; b[2] = t;
                gx.stripOdd = !gx.stripOdd;
            }
            gx.stripPrevOk = FALSE;
            i = end;
            continue;
        }
        for (; i < end; i++) {
            const GVtx *p[3];
            GVtx *t;
            int odd = gx.stripOdd;
            DL_VERTEX(b[2]);
            p[0] = b[odd];
            p[1] = b[odd ^ 1];
            p[2] = b[2];
            emit_or_drop(p, 3, TRUE);
            t = b[0]; b[0] = b[1]; b[1] = b[2]; b[2] = t;
            gx.stripOdd = !odd;
        }
    }
}

RT_DL static void dl_tris(const DlRun *d) { /* separate triangles */
    DL_LOCALS;
    for (k = 0; i < nv; k++, box += DL_BOX) {
        end = (k + 1) * DL_CH < nv ? (k + 1) * DL_CH : nv;
        /* The chunk is outside and ends with a whole triangle, so its vertices need not be made:
         * the next ones fill the slots before any is read. */
        if (cull && gx.primCount == 0 && end - i >= 3 && kMod3[end - i - 1] == 2 && pl->npoly < POLY_MAX &&
            DL_OUT(box)) {
            DL_SKIPPED(end - i);
#ifdef GPU3D_DL_CHECK /* it compares the slots */
            rec += (end - i - 3) * 5;
            DL_VERTEX_FN(b[0]);
            DL_VERTEX_FN(b[1]);
            DL_VERTEX_FN(b[2]);
#else
            rec += (end - i) * 5;
#endif
            gx.stripPrevOk = FALSE;
            i = end;
            continue;
        }
        for (; i < end; i++) {
            DL_VERTEX(b[gx.primCount < 3 ? gx.primCount : 3]);
            if (++gx.primCount == 3) {
                const GVtx *p[3];
                p[0] = b[0]; p[1] = b[1]; p[2] = b[2];
                emit_or_drop(p, 3, FALSE);
                gx.primCount = 0;
            }
        }
    }
}

RT_DL static void dl_quads(const DlRun *d) { /* separate quads */
    DL_LOCALS;
    for (k = 0; i < nv; k++, box += DL_BOX) {
        end = (k + 1) * DL_CH < nv ? (k + 1) * DL_CH : nv;
        if (cull && gx.primCount == 0 && end - i >= 4 && !((end - i) & 3) && pl->npoly < POLY_MAX && DL_OUT(box)) {
            DL_SKIPPED(end - i);
#ifdef GPU3D_DL_CHECK
            rec += (end - i - 4) * 5;
            DL_VERTEX_FN(b[0]);
            DL_VERTEX_FN(b[1]);
            DL_VERTEX_FN(b[2]);
            DL_VERTEX_FN(b[3]);
#else
            rec += (end - i) * 5;
#endif
            gx.stripPrevOk = FALSE;
            i = end;
            continue;
        }
        for (; i < end; i++) {
            DL_VERTEX(b[gx.primCount < 3 ? gx.primCount : 3]);
            if (++gx.primCount == 4) {
                const GVtx *p[4];
                p[0] = b[0]; p[1] = b[1]; p[2] = b[2]; p[3] = b[3];
                emit_or_drop(p, 4, FALSE);
                gx.primCount = 0;
            }
        }
    }
}

RT_DL static void dl_qstrip(const DlRun *d) { /* quad strips: v0 v1 v3 v2, then v2 v3 v5 v4, ... */
    DL_LOCALS;
    u32 first = gx.primCount == 0 ? 2 : DL_CH;
    for (; i < nv && gx.primCount < 2; i++) {
        DL_VERTEX_FN(b[gx.primCount]);
        gx.primCount++;
    }
    for (k = 0; i < nv; k++, box += DL_BOX) {
        end = (k + 1) * DL_CH < nv ? (k + 1) * DL_CH : nv;
        /* The chunk is outside and starts at a pair: drop its quads, swap the slots as they would
         * have, and make its last two pairs. */
        if (cull && gx.primCount == 2 && end - i >= 4 && !((end - i) & 1) && (i == k * DL_CH ? k > 0 : i == first) &&
            pl->npoly < POLY_MAX && DL_OUT(box)) {
            u32 j;
            GVtx *t;
            DL_SKIPPED(end - i);
            if ((end - i - 4) & 2) {
                t = b[0]; b[0] = b[2]; b[2] = t;
                t = b[1]; b[1] = b[3]; b[3] = t;
            }
            rec += (end - i - 4) * 5;
            for (j = 0; j < 2; j++) {
                DL_VERTEX_FN(b[2]);
                DL_VERTEX_FN(b[3]);
                t = b[0]; b[0] = b[2]; b[2] = t;
                t = b[1]; b[1] = b[3]; b[3] = t;
            }
            gx.stripPrevOk = FALSE;
            i = end;
            continue;
        }
        for (; i < end; i++) {
            if (gx.primCount < 3) {
                DL_VERTEX_FN(b[gx.primCount]);
                gx.primCount++;
            } else {
                const GVtx *p[4];
                GVtx *t;
                DL_VERTEX(b[3]);
                p[0] = b[0]; p[1] = b[1]; p[2] = b[3]; p[3] = b[2];
                emit_or_drop(p, 4, TRUE);
                t = b[0]; b[0] = b[2]; b[2] = t;
                t = b[1]; b[1] = b[3]; b[3] = t;
                gx.primCount = 2;
            }
        }
    }
}
#undef DL_VERTEX
#undef DL_VERTEX_FN
#undef DL_VERTEX_OF
#undef DL_OUT
#undef DL_LOCALS

/* Texture matrix mode 3 (coordinates from the vertex position), vertex by vertex as
 * vertex_submit_in does it */
__attribute__((noinline)) static void dl_run_mode3(u32 h, u32 nv, const u32 *rec, u32 rgbIn, u32 inMask) {
    int lim = gx.primType == 2 ? 2 : 3;
    u32 i;
    for (i = 0; i < nv; i++, rec += 5) {
        int slot = gx.primCount < lim ? gx.primCount : lim;
        GVtx *v = sGP[slot];
        gx.vtx[0] = (s16)u2f(rec[0]);
        gx.vtx[1] = (s16)u2f(rec[1]);
        gx.vtx[2] = (s16)u2f(rec[2]);
        if (!(h & DL_TEX_IN)) {
            gx.texRaw[0] = (s16)(rec[4] & 0xFFFF);
            gx.texRaw[1] = (s16)(rec[4] >> 16);
        }
        xmtrx_apply(u2f(rec[0]), u2f(rec[1]), u2f(rec[2]), v->c);
        v->rgb = rec[3] ^ ((rec[3] ^ rgbIn) & inMask);
        vertex_texcoord3_f(v);
        vertex_finish_f(v);
        prim_add_f();
    }
}

/* Makes a run's vertices and sets the state the run leaves. */
RT_DL static void dl_run(const u32 *r) {
    u32 h = r[0], nv = r[1];
#ifdef GPU3D_DL_STATS
    sDlVerts += nv; sDlRuns++; if (nv < 6) sDlSmall += nv;
#endif
    if (nv && gx.inBegin && (update_clip_f(), !sAllOut)) {
        int mode = tex_mode();
        DlRun d;
        d.inMask = (h & DL_COLOR_IN) ? ~0u : 0;
        d.rgbIn = ((u32)sC8[gx.color[0]] << 16) | ((u32)sC8[gx.color[1]] << 8) | sC8[gx.color[2]];
        d.a0 = 1.0f; d.a1 = 0.0f; d.a2 = 0.0f; d.a3 = 1.0f; d.a4 = 0.0f; d.a5 = 0.0f;
        update_clip_f();
        if (h & DL_TEX_IN) {
            d.a0 = d.a3 = 0.0f;
            d.a4 = sTcF[0];
            d.a5 = sTcF[1];
        } else if (mode == 1) {
            if (!sTexFOk) tex_f_build();
            d.a0 = sTexF[0]; d.a1 = sTexF[1]; d.a2 = sTexF[2]; d.a3 = sTexF[3]; d.a4 = sTexF[4]; d.a5 = sTexF[5];
        }
        if (mode == 3) {
            dl_run_mode3(h, nv, r + 5, d.rgbIn, d.inMask);
        } else {
            d.rec = r + 5;
            d.box = r + 5 + nv * 5;
            d.nv = nv;
#ifdef GPU3D_NO_CULL
            d.cull = 0;
#else
            d.cull = nv >= 6 && sLists[gx.build]->npoly < POLY_MAX;
#endif
            d.kind = 0;
            vp_check();
            if (d.cull && sPlanesGen != sClipGen) dl_planes();
            if (d.cull && nv > DL_CH) d.kind = dl_box_kind(sPlanes, d.box + dl_nch(nv) * DL_BOX);
            switch (gx.primType) {
            case 0: dl_tris(&d); break;
            case 2: dl_strip(&d); break;
            case 1: dl_quads(&d); break;
            default: dl_qstrip(&d); break;
            }
        }
    }
    if (h & DL_POS) {
        gx.vtx[0] = (s16)(r[2] & 0xFFFF);
        gx.vtx[1] = (s16)(r[2] >> 16);
        gx.vtx[2] = (s16)(r[3] & 0xFFFF);
    }
    if (h & DL_COLOR) set_color15(r[3] >> 16);
    if (h & DL_TEX) cmd_texcoord(r[4]);
}

/* Replays the list if it is known. FALSE: the caller has to decode it. */
static BOOL dl_try(const u32 *w, u32 n) {
    DlEntry *e = &sDl[dl_slot(w, n)];
    const u32 *o;
    u32 a, b;
    dl_sum(w, n, &a, &b);
    if (e->src != w || e->n != n || e->sumA != a || e->sumB != b) { /* seen for the first time */
        e->src = w;
        e->n = n;
        e->sumA = a;
        e->sumB = b;
        e->ops = NULL;
        e->no = FALSE;
        return FALSE;
    }
    if (e->no) return FALSE;
    if (!e->ops) {
        BOOL full;
        e->ops = dl_compile(w, n, &full);
        if (!e->ops && full) { /* restart the pool */
            int i;
            for (i = 0; i < DL_SLOTS; i++) sDl[i].ops = NULL;
            sDlUsed = 0;
            e->ops = dl_compile(w, n, &full);
        }
        if (!e->ops) {
            e->no = TRUE;
            return FALSE;
        }
    }
    for (o = e->ops;;) {
        u32 h = o[0];
        if ((h & 0xFF) == DL_OP_RUN) {
            dl_run(o);
            o += 5 + o[1] * 5 + dl_box_words(o[1]);
        } else if ((h & 0xFF) == DL_OP_CMD) {
            gx_exec((u8)(h >> 8), w + o[1]);
            o += 2;
        } else {
            return TRUE;
        }
    }
}
#endif

#ifndef HW_GPU_EXTERNAL /* the software rasterizer */
/* ==================================================================== */
/* Rendering: textures                                                  */
/* ==================================================================== */

typedef struct {
    int fmt;
    u32 addr;
    u32 pal;
    int w, h;
    BOOL repS, repT, flipS, flipT, col0;
} TexInfo;

static u8 tex8(u32 a) {
    const u8 *p = sRC.texPage[(a >> 14) & 31];
    return p ? p[a & 0x3FFF] : 0;
}

static u16 tex16(u32 a) {
    const u8 *p = sRC.texPage[(a >> 14) & 31];
    if (!p) return 0;
    a &= 0x3FFE;
    return (u16)(p[a] | (p[a + 1] << 8));
}

static u16 pal16(u32 a) {
    u32 s = a >> 14;
    const u8 *p;
    if (s >= 6) return 0;
    p = sRC.palPage[s];
    if (!p) return 0;
    a &= 0x3FFE;
    return (u16)(p[a] | (p[a + 1] << 8));
}

static void tex_setup(TexInfo *t, u32 param, u32 pltt) {
    t->fmt = (int)((param >> 26) & 7);
    t->addr = (param & 0xFFFF) << 3;
    t->w = 8 << ((param >> 20) & 7);
    t->h = 8 << ((param >> 23) & 7);
    t->repS = (param >> 16) & 1;
    t->repT = (param >> 17) & 1;
    t->flipS = (param >> 18) & 1;
    t->flipT = (param >> 19) & 1;
    t->col0 = (param >> 29) & 1;
    t->pal = (t->fmt == 2) ? (pltt & 0x1FFF) << 3 : (pltt & 0x1FFF) << 4;
}

static int wrap_coord(int c, int size, BOOL repeat, BOOL flip) {
    if (repeat) {
        if (flip && (c & size)) return (size - 1) - (c & (size - 1));
        return c & (size - 1);
    }
    if (c < 0) return 0;
    if (c >= size) return size - 1;
    return c;
}

static u16 mix555(u16 a, u16 b, int wa, int wb) {
    int div = wa + wb, k;
    u16 r = 0;
    for (k = 0; k < 15; k += 5) {
        int ca = (a >> k) & 31, cb = (b >> k) & 31;
        r |= (u16)(((ca * wa + cb * wb) / div) << k);
    }
    return r;
}

/* Texel at (s, u) in whole texels. Returns alpha 0-31 and BGR555 in *c. */
static int tex_sample(const TexInfo *t, int s, int u, u16 *c) {
    u32 texel;
    s = wrap_coord(s, t->w, t->repS, t->flipS);
    u = wrap_coord(u, t->h, t->repT, t->flipT);
    texel = (u32)u * (u32)t->w + (u32)s;
    switch (t->fmt) {
    case 1: { /* A3I5 */
        u8 v = tex8(t->addr + texel);
        int a = v >> 5;
        *c = pal16(t->pal + (v & 31) * 2u);
        return (a << 2) | (a >> 1);
    }
    case 2: { /* 4 colors */
        int v = (tex8(t->addr + (texel >> 2)) >> ((texel & 3) * 2)) & 3;
        if (v == 0 && t->col0) return 0;
        *c = pal16(t->pal + (u32)v * 2);
        return 31;
    }
    case 3: { /* 16 colors */
        int v = (tex8(t->addr + (texel >> 1)) >> ((texel & 1) * 4)) & 15;
        if (v == 0 && t->col0) return 0;
        *c = pal16(t->pal + (u32)v * 2);
        return 31;
    }
    case 4: { /* 256 colors */
        int v = tex8(t->addr + texel);
        if (v == 0 && t->col0) return 0;
        *c = pal16(t->pal + (u32)v * 2);
        return 31;
    }
    case 5: { /* 4x4 compressed */
        u32 blk = t->addr + ((u32)(u >> 2) * (u32)(t->w >> 2) + (u32)(s >> 2)) * 4;
        int code = (tex8(blk + (u32)(u & 3)) >> ((s & 3) * 2)) & 3;
        u32 iaddr = 0x20000 + ((blk & 0x1FFFF) >> 1) + ((((blk >> 17) & 3) == 2) ? 0x10000 : 0);
        u16 info = tex16(iaddr);
        u32 base = t->pal + (u32)(info & 0x3FFF) * 4;
        int mode = info >> 14;
        if (code < 2 || mode == 2) {
            *c = pal16(base + (u32)code * 2);
            return 31;
        }
        switch (mode) {
        case 0:
            if (code == 3) return 0;
            *c = pal16(base + 4);
            return 31;
        case 1:
            if (code == 3) return 0;
            *c = mix555(pal16(base), pal16(base + 2), 1, 1);
            return 31;
        default:
            if (code == 2) *c = mix555(pal16(base), pal16(base + 2), 5, 3);
            else *c = mix555(pal16(base), pal16(base + 2), 3, 5);
            return 31;
        }
    }
    case 6: { /* A5I3 */
        u8 v = tex8(t->addr + texel);
        *c = pal16(t->pal + (v & 7) * 2u);
        return v >> 3;
    }
    case 7: { /* direct color */
        u16 v = tex16(t->addr + texel * 2);
        *c = v;
        return (v & 0x8000) ? 31 : 0;
    }
    default: *c = 0; return 31;
    }
}

/*
 * Bilinear sample (hw_tex_filter, hw.h). (s, u) is the sample point in 1/256 texels, less half a
 * texel. Colors are weighted by alpha, so transparent texels do not bleed in. A3I5 and A5I3 return
 * the weighted alpha, other formats are opaque from half the weight up. Returns alpha 0-31 and the
 * 6-bit color in c6[3].
 */
static int tex_bilinear(const TexInfo *t, int s, int u, int *c6) {
    int s0 = s >> 8, u0 = u >> 8, fs = s & 255, fu = u & 255;
    int w[4], k, wa = 0, d = 0, r = 0, g = 0, b = 0;
    w[0] = (256 - fs) * (256 - fu);
    w[1] = fs * (256 - fu);
    w[2] = (256 - fs) * fu;
    w[3] = fs * fu;
    for (k = 0; k < 4; k++) {
        u16 c = 0;
        int a, wk;
        if (!w[k]) continue;
        a = tex_sample(t, s0 + (k & 1), u0 + (k >> 1), &c);
        if (!a) continue;
        wk = w[k] * a; /* at most 65536 x 31 */
        wa += wk;
        wk >>= 5;      /* keeps the 6-bit color sums within an int */
        d += wk;
        r += wk * exp6(c & 31);
        g += wk * exp6((c >> 5) & 31);
        b += wk * exp6((c >> 10) & 31);
    }
    if (!d) return 0;
    c6[0] = (r + (d >> 1)) / d;
    c6[1] = (g + (d >> 1)) / d;
    c6[2] = (b + (d >> 1)) / d;
    if (t->fmt == 1 || t->fmt == 6) return (wa + 32768) >> 16;
    return wa >= 31 * 32768 ? 31 : 0;
}

/* ==================================================================== */
/* Rendering: rasterizer                                                */
/* ==================================================================== */

typedef struct {
    int mode;
    int alpha;
    int id;
    BOOL wire, front, fog, depthEq, transDepth, textured;
    BOOL bilinear; /* s and t are in 1/256 texels (tex_bilinear) */
    int shadow; /* 0 = normal, 1 = shadow mask (ID 0), 2 = shadow */
    TexInfo tex;
} PolyCtx;

typedef struct {
    int x, y;
    double iw; /* 1 / w */
    double z;  /* z-buffer depth */
    double a[5]; /* r, g, b, s, t, each divided by w */
} RVtx;

typedef struct {
    double x, iw, z;
    double a[5];
} Edge;

static void edge_at(const RVtx *p, const RVtx *q, double yc, Edge *e) {
    double f = (q->y != p->y) ? (yc - p->y) / (double)(q->y - p->y) : 0.0;
    int k;
    if (f < 0.0) f = 0.0;
    if (f > 1.0) f = 1.0;
    e->x = p->x + (q->x - p->x) * f;
    e->iw = p->iw + (q->iw - p->iw) * f;
    e->z = p->z + (q->z - p->z) * f;
    for (k = 0; k < 5; k++) e->a[k] = p->a[k] + (q->a[k] - p->a[k]) * f;
}

static void edge_from_vtx(const RVtx *p, Edge *e) {
    int k;
    e->x = p->x;
    e->iw = p->iw;
    e->z = p->z;
    for (k = 0; k < 5; k++) e->a[k] = p->a[k];
}

/* Pixels an edge covers on one scanline (for edge flags and wireframe). */
static int edge_width(const RVtx *p, const RVtx *q) {
    int dy = q->y - p->y, dx = q->x - p->x;
    if (dx < 0) dx = -dx;
    if (dy <= 0) return 1;
    return dx > dy ? (dx + dy - 1) / dy : 1;
}

static int clamp63(int v) {
    return v < 0 ? 0 : (v > 63 ? 63 : v);
}

/* floor() for values in int range */
static int ifloor(double v) {
    int i = (int)v;
    return i - (v < (double)i);
}

/* Combines vertex color and texture. Returns alpha 0-31. */
static int shade(const PolyCtx *pc, int vr, int vg, int vb, int s, int t, int *out) {
    int a = pc->alpha;
    int r = vr, gg = vg, b = vb;
    int hr = 0, hg = 0, hb = 0;
    BOOL highlight = FALSE;

    if (pc->mode == 2) {
        const u8 *tc = sRC.toon[vr >> 1];
        if (sRC.disp & D3_HIGHLIGHT) {
            /* The vertex's red is used for all three channels: R = ((Rt + 1) * (Rv + 1) - 1) / 64 +
             * Rs, G = ((Gt + 1) * (Rv + 1) - 1) / 64 + Gs, ... */
            hr = tc[0]; hg = tc[1]; hb = tc[2];
            gg = vg = vr;
            b = vb = vr;
            highlight = TRUE;
        } else {
            r = vr = tc[0]; gg = vg = tc[1]; b = vb = tc[2];
        }
    }
    if (pc->textured) {
        int ta, tr, tg, tb;
        if (pc->bilinear) {
            int c6[3] = { 0, 0, 0 };
            ta = tex_bilinear(&pc->tex, s, t, c6);
            tr = c6[0];
            tg = c6[1];
            tb = c6[2];
        } else {
            u16 c = 0;
            ta = tex_sample(&pc->tex, s, t, &c);
            tr = exp6(c & 31);
            tg = exp6((c >> 5) & 31);
            tb = exp6((c >> 10) & 31);
        }
        if (pc->mode == 1) { /* decal */
            if (ta == 31) {
                r = tr; gg = tg; b = tb;
            } else if (ta != 0) {
                int at = exp6(ta);
                r = (tr * at + vr * (63 - at)) >> 6;
                gg = (tg * at + vg * (63 - at)) >> 6;
                b = (tb * at + vb * (63 - at)) >> 6;
            }
        } else { /* modulate, toon, highlight, shadow */
            r = ((tr + 1) * (vr + 1) - 1) >> 6;
            gg = ((tg + 1) * (vg + 1) - 1) >> 6;
            b = ((tb + 1) * (vb + 1) - 1) >> 6;
            a = ((ta + 1) * (a + 1) - 1) >> 5;
        }
    }
    if (highlight) {
        r = clamp63(r + hr);
        gg = clamp63(gg + hg);
        b = clamp63(b + hb);
    }
    out[0] = r;
    out[1] = gg;
    out[2] = b;
    return a;
}

static int sPickIdx = -1;
static char sPickInfo[256];

static void draw_span(const PolyCtx *pc, int y, const Edge *l, const Edge *r, int xs, int xe, int edgeL,
                      int edgeR, BOOL allEdge) {
    double dx = r->x - l->x;
    double inv = dx > 0.0 ? 1.0 / dx : 0.0;
    double da[5], diw = r->iw - l->iw, dz = r->z - l->z;
    int eL = xs + edgeL, eR = xe - edgeR;
    int x, x0 = xs < 0 ? 0 : xs, x1 = xe > sW ? sW : xe;
    int row = y * sW, k;
    u32 disp = sRC.disp;

    for (k = 0; k < 5; k++) da[k] = r->a[k] - l->a[k];

    for (x = x0; x < x1; x++) {
        int idx = row + x;
        BOOL edge = allEdge || x < eL || x >= eR;
        double f, iw, wv;
        u32 depth, dst;
        BOOL pass;
        int col[3], a, s, t, vr, vg, vb;

        if (pc->wire && !edge) continue;

        f = (x + 0.5 - l->x) * inv;
        if (f < 0.0) f = 0.0;
        if (f > 1.0) f = 1.0;
        /* In z-buffer mode 1 / iw is computed only for pixels that pass the depth test. */
        wv = 0.0;
        if (sRC.wbuffer) {
            iw = l->iw + diw * f;
            wv = 1.0 / iw;
            depth = wv >= 16777215.0 ? 0xFFFFFF : (u32)wv;
        } else {
            double z = l->z + dz * f;
            depth = z <= 0.0 ? 0 : (z >= 16777215.0 ? 0xFFFFFF : (u32)z);
        }

        dst = sDepth[idx];
        if (pc->depthEq) {
            u32 diff = depth > dst ? depth - dst : dst - depth;
            pass = diff <= sRC.eqMargin;
        } else {
            /* front-facing pixels may replace back-facing opaque ones at equal depth */
            pass = depth < dst ||
                   (depth == dst && pc->front && (sFlags[idx] & (PF_BACK | PF_TRANS)) == PF_BACK);
        }
        if (sRC.debugNoDepth) pass = TRUE;

        if (pc->shadow == 1) {
            if (!pass) sStencil[idx] = 1;
            continue;
        }
        if (!pass) continue;
        if (pc->shadow == 2 && (!sStencil[idx] || sOpaqueId[idx] == pc->id)) continue;
        if (!sRC.wbuffer) {
            iw = l->iw + diw * f;
            wv = 1.0 / iw;
        }

        vr = (int)((l->a[0] + da[0] * f) * wv + 0.5) >> 4;
        vg = (int)((l->a[1] + da[1] * f) * wv + 0.5) >> 4;
        vb = (int)((l->a[2] + da[2] * f) * wv + 0.5) >> 4;
        vr = clamp63(vr);
        vg = clamp63(vg);
        vb = clamp63(vb);
        s = t = 0;
        if (pc->textured) {
            if (pc->bilinear) {
                /* 1/256 texels, less half a texel (tex_bilinear) */
                s = ifloor((l->a[3] + da[3] * f) * wv * 16.0 + 0.016) - 128;
                t = ifloor((l->a[4] + da[4] * f) * wv * 16.0 + 0.016) - 128;
            } else {
                s = ifloor((l->a[3] + da[3] * f) * wv + 1e-3) >> 4;
                t = ifloor((l->a[4] + da[4] * f) * wv + 1e-3) >> 4;
            }
        }

        a = shade(pc, vr, vg, vb, s, t, col);
        if (idx == sPickIdx)
            snprintf(sPickInfo, sizeof sPickInfo,
                     "pick: textured=%d fmt=%d addr=%05X pal=%05X size=%dx%d s=%d t=%d vtx=%d,%d,%d -> col=%d,%d,%d a=%d mode=%d",
                     pc->textured, pc->tex.fmt, pc->tex.addr, pc->tex.pal, pc->tex.w, pc->tex.h, s, t, vr, vg, vb,
                     col[0], col[1], col[2], a, pc->mode);
        if (a == 0) continue;
        if ((disp & D3_ALPHA_TEST) && a <= sRC.alphaRef) continue;

        if (a == 31) {
            sColR[idx] = (u8)col[0];
            sColG[idx] = (u8)col[1];
            sColB[idx] = (u8)col[2];
            sColA[idx] = 31;
            sDepth[idx] = depth;
            sOpaqueId[idx] = (u8)pc->id;
            sFlags[idx] = (u8)((pc->fog ? PF_FOG : 0) | (edge ? PF_EDGE : 0) | (pc->front ? 0 : PF_BACK));
        } else {
            u8 fl = sFlags[idx];
            if ((fl & PF_TRANS) && sTransId[idx] == pc->id) continue;
            if ((disp & D3_BLEND) && sColA[idx] != 0) {
                sColR[idx] = (u8)((col[0] * (a + 1) + sColR[idx] * (31 - a)) >> 5);
                sColG[idx] = (u8)((col[1] * (a + 1) + sColG[idx] * (31 - a)) >> 5);
                sColB[idx] = (u8)((col[2] * (a + 1) + sColB[idx] * (31 - a)) >> 5);
                if (a > sColA[idx]) sColA[idx] = (u8)a;
            } else {
                sColR[idx] = (u8)col[0];
                sColG[idx] = (u8)col[1];
                sColB[idx] = (u8)col[2];
                sColA[idx] = (u8)a;
            }
            if (pc->transDepth) sDepth[idx] = depth;
            sFlags[idx] = (u8)(PF_TRANS | (fl & PF_BACK) | ((pc->fog && (fl & PF_FOG)) ? PF_FOG : 0));
            sTransId[idx] = (u8)pc->id;
        }
    }
}

/* Draws rows y0 to y1 - 1 of polygon p. */
static void raster_polygon(const Poly *p, const SVtx *sv, int y0, int y1) {
    PolyCtx pc;
    RVtx rv[POLY_VTX_MAX];
    int n = p->nv, i, top = 0, y, ymin = p->ymin, ymax = p->ymax;
    int ia, na, ib, nb, ystart, yend;
    int fmt = (int)((p->tex >> 26) & 7);

    /* A polygon covers rows ymin to ymax - 1, or ymin alone if its height is zero. */
    if (ymin == ymax ? (ymin < y0 || ymin >= y1) : (ymax <= y0 || ymin >= y1)) return;

    pc.mode = (int)((p->attr >> 4) & 3);
    pc.alpha = (int)((p->attr >> 16) & 31);
    pc.wire = pc.alpha == 0;
    if (pc.wire) pc.alpha = 31;
    pc.id = (int)((p->attr >> 24) & 63);
    pc.front = p->front;
    pc.fog = (p->attr & PA_FOG) != 0;
    pc.depthEq = (p->attr & PA_DEPTH_EQUAL) != 0;
    pc.transDepth = (p->attr & PA_TRANS_DEPTH) != 0;
    pc.shadow = pc.mode == 3 ? (pc.id == 0 ? 1 : 2) : 0;
    pc.textured = (sRC.disp & D3_TEXTURE) && fmt != 0;
    if (pc.textured) tex_setup(&pc.tex, p->tex, p->pltt);
    /* 1 filters only textures repeated in S or T, the world's (hw.h, hw_tex_filter) */
    pc.bilinear = pc.textured && (sRC.filter == 2 || (sRC.filter == 1 && (p->tex & (3u << 16))));

    if (n < 3 || n > POLY_VTX_MAX) return;
    if (ymax <= 0 && ymin < 0) return;

    for (i = 0; i < n; i++) {
        const SVtx *s = &sv[i];
        double iw = 1.0 / (double)(s->w > 0 ? s->w : 1);
        rv[i].x = s->x;
        rv[i].y = s->y;
        rv[i].iw = iw;
        rv[i].z = (double)s->z;
        rv[i].a[0] = s->col[0] * iw;
        rv[i].a[1] = s->col[1] * iw;
        rv[i].a[2] = s->col[2] * iw;
        rv[i].a[3] = s->tc[0] * iw;
        rv[i].a[4] = s->tc[1] * iw;
        if (rv[i].y < rv[top].y) top = i;
    }

    if (ymin == ymax) {
        /* zero height: one horizontal line */
        int il = 0, ir = 0, xe;
        Edge l, r;
        for (i = 1; i < n; i++) {
            if (rv[i].x < rv[il].x) il = i;
            if (rv[i].x > rv[ir].x) ir = i;
        }
        edge_from_vtx(&rv[il], &l);
        edge_from_vtx(&rv[ir], &r);
        xe = rv[ir].x > rv[il].x ? rv[ir].x : rv[il].x + 1;
        draw_span(&pc, ymin, &l, &r, rv[il].x, xe, 0, 0, TRUE);
        return;
    }

    ia = ib = top;
    na = (top + 1) % n;
    nb = (top + n - 1) % n;
    ystart = ymin < y0 ? y0 : ymin;
    yend = ymax > y1 ? y1 : ymax;
    for (y = ymin; y < yend; y++) {
        int guard;
        Edge ea, eb;
        const Edge *l, *r;
        int wa, wb, wl, wr, xs, xe;

        for (guard = 0; rv[na].y <= y && guard < n; guard++) {
            ia = na;
            na = (na + 1) % n;
        }
        for (guard = 0; rv[nb].y <= y && guard < n; guard++) {
            ib = nb;
            nb = (nb + n - 1) % n;
        }
        if (y < ystart) continue;

        edge_at(&rv[ia], &rv[na], y + 0.5, &ea);
        edge_at(&rv[ib], &rv[nb], y + 0.5, &eb);
        wa = edge_width(&rv[ia], &rv[na]);
        wb = edge_width(&rv[ib], &rv[nb]);
        if (ea.x <= eb.x) {
            l = &ea; r = &eb; wl = wa; wr = wb;
        } else {
            l = &eb; r = &ea; wl = wb; wr = wa;
        }
        xs = (int)ceil(l->x - 0.5);
        xe = (int)ceil(r->x - 0.5);
        if (xe <= xs) xe = xs + 1;
        draw_span(&pc, y, l, r, xs, xe, wl, wr, y == ymin || y == ymax - 1);
    }
}

/* ==================================================================== */
/* Rendering: frame                                                     */
/* ==================================================================== */

/*
 * tv layout, dual 3D: the last list of each layer, kept to be drawn together. Not in save states:
 * after a load the tv frame shows one layer until the other is drawn again.
 */
static PolyList sDual[2];

/* Set while render_dual draws the second layer over the first one's color. */
static BOOL sKeepColor;

/* Clears rows y0 to y1 - 1 of the render target. */
static void clear_rows(int y0, int y1) {
    u32 cc = rreg32(RR_CLEAR_COLOR);
    u8 cr = (u8)exp6(cc & 31), cg = (u8)exp6((cc >> 5) & 31), cb = (u8)exp6((cc >> 10) & 31);
    u8 ca = (u8)((cc >> 16) & 31);
    u8 cid = (u8)((cc >> 24) & 63);
    u8 cfog = (cc & 0x8000) ? PF_FOG : 0;
    int i, i0 = y0 * sW, i1 = y1 * sW;
    size_t len = (size_t)(i1 - i0);

    memset(sTransId + i0, 0, len);
    memset(sStencil + i0, 0, len);
    memset(sOpaqueId + i0, cid, len);

    if (sKeepColor) {
        u32 cd = expand_depth(rreg16(RR_CLEAR_DEPTH));
        for (i = i0; i < i1; i++) sDepth[i] = cd;
        memset(sFlags + i0, cfog, len);
    } else if (sRC.disp & D3_CLEAR_IMAGE) {
        /* rear-plane bitmap: color in texture slot 2, depth + fog in slot 3 */
        u32 ofs = rreg16(RR_CLRIMAGE_OFS);
        int ox = (int)(ofs & 0xFF), oy = (int)((ofs >> 8) & 0xFF), x, y;
        if (sW != SCR_W) {
            ox -= sOrgX; /* tv screen: the DS part keeps its place */
            oy -= HW_TV_ORIGIN_Y;
        }
        for (y = y0; y < y1; y++) {
            for (x = 0; x < sW; x++) {
                u32 o = ((u32)((y / sScale + oy) & 0xFF) << 9) | ((u32)((x / sScale + ox) & 0xFF) << 1);
                u16 c = tex16(0x40000 + o);
                u16 d = tex16(0x60000 + o);
                i = y * sW + x;
                sColR[i] = (u8)exp6(c & 31);
                sColG[i] = (u8)exp6((c >> 5) & 31);
                sColB[i] = (u8)exp6((c >> 10) & 31);
                sColA[i] = (c & 0x8000) ? 31 : 0;
                sDepth[i] = expand_depth(d);
                sFlags[i] = (d & 0x8000) ? PF_FOG : 0;
            }
        }
    } else {
        u32 cd = expand_depth(rreg16(RR_CLEAR_DEPTH));
        memset(sColR + i0, cr, len);
        memset(sColG + i0, cg, len);
        memset(sColB + i0, cb, len);
        memset(sColA + i0, ca, len);
        memset(sFlags + i0, cfog, len);
        for (i = i0; i < i1; i++) sDepth[i] = cd;
    }
}

/* Marks the edges in rows y0 to y1 - 1. Reads the ids and depths of the rows around them. */
static void edge_mark(int y0, int y1) {
    u32 cc = rreg32(RR_CLEAR_COLOR);
    int clearId = (int)((cc >> 24) & 63);
    u32 clearZ = expand_depth(rreg16(RR_CLEAR_DEPTH));
    int x, y, d = sScale; /* one DS or tv pixel, so that edges keep their width in a scaled frame */
    for (y = y0; y < y1; y++) {
        for (x = 0; x < sW; x++) {
            int idx = y * sW + x, id, k;
            u32 z;
            BOOL mark = FALSE;
            if (!(sFlags[idx] & PF_EDGE)) continue;
            id = sOpaqueId[idx];
            z = sDepth[idx];
            for (k = 0; k < 4 && !mark; k++) {
                int nx = x + (k == 0 ? -d : k == 1 ? d : 0);
                int ny = y + (k == 2 ? -d : k == 3 ? d : 0);
                int nid;
                u32 nz;
                if (nx < 0 || nx >= sW || ny < 0 || ny >= sH) {
                    nid = clearId;
                    nz = clearZ;
                } else {
                    nid = sOpaqueId[ny * sW + nx];
                    nz = sDepth[ny * sW + nx];
                }
                if (nid != id && z < nz) mark = TRUE;
            }
            if (mark) {
                u32 ec = rreg16(RR_EDGE_COLOR + (u32)(id >> 3) * 2);
                sColR[idx] = (u8)exp6(ec & 31);
                sColG[idx] = (u8)exp6((ec >> 5) & 31);
                sColB[idx] = (u8)exp6((ec >> 10) & 31);
            }
        }
    }
}

static void apply_fog(int y0, int y1) {
    u32 fc = rreg32(RR_FOG_COLOR);
    int fr = exp6(fc & 31), fg = exp6((fc >> 5) & 31), fb = exp6((fc >> 10) & 31);
    int fa = (int)((fc >> 16) & 31);
    u32 ofs = (rreg16(RR_FOG_OFFSET) & 0x7FFF) * 0x200; /* in 24-bit depth units */
    int shift = (int)((sRC.disp >> 8) & 15);
    BOOL alphaOnly = (sRC.disp & D3_FOG_ALPHA) != 0;
    u32 table[34];
    int i;

    /* FOG_STEP = 0x400 >> FOG_SHIFT (15-bit depth units). Entry n of FOG_TABLE belongs to
     * depth FOG_OFFSET + (n + 1) * FOG_STEP: below FOG_OFFSET + FOG_STEP the density is
     * entry 0, from FOG_OFFSET + 32 * FOG_STEP on it is entry 31, and in between it is
     * interpolated. table[] holds the entries one slot up, padded at both ends. */
    for (i = 0; i < 32; i++) table[i + 1] = rreg8(RR_FOG_TABLE + (u32)i) & 0x7F;
    table[0] = table[1];
    table[33] = table[32];

    for (i = y0 * sW; i < y1 * sW; i++) {
        u32 n, frac;
        int d;
        if (!(sFlags[i] & PF_FOG)) continue;
        if (sDepth[i] < ofs) {
            n = 0;
            frac = 0;
        } else {
            /* 24-bit depth difference scaled to 17 fraction bits per step */
            u64 z = (u64)((sDepth[i] - ofs) >> 2) << shift;
            if (z >= (u64)32 << 17) {
                n = 32;
                frac = 0;
            } else {
                n = (u32)(z >> 17);
                frac = (u32)z & 0x1FFFF;
            }
        }
        d = (int)((table[n] * (0x20000 - frac) + table[n + 1] * frac) >> 17);
        if (d >= 127) d = 128;
        if (!alphaOnly) {
            sColR[i] = (u8)((fr * d + sColR[i] * (128 - d)) >> 7);
            sColG[i] = (u8)((fg * d + sColG[i] * (128 - d)) >> 7);
            sColB[i] = (u8)((fb * d + sColB[i] * (128 - d)) >> 7);
        }
        sColA[i] = (u8)((fa * d + sColA[i] * (128 - d)) >> 7);
    }
}

static const Poly *sSortList;

static int poly_cmp(const void *pa, const void *pb) {
    int ia = *(const int *)pa, ib = *(const int *)pb;
    const Poly *a = &sSortList[ia], *b = &sSortList[ib];
    if (a->ymax != b->ymax) return a->ymax - b->ymax;
    if (a->ymin != b->ymin) return a->ymin - b->ymin;
    return ia - ib;
}

static BOOL poly_translucent(const Poly *p) {
    int a = (int)((p->attr >> 16) & 31);
    int fmt = (int)((p->tex >> 26) & 7);
    return (a != 0 && a != 31) || fmt == 1 || fmt == 6;
}

/* A frame is rendered in bands of rows, one thread each (hw_parallel_for). Each band draws all
 * polygons clipped to its rows. Edge marking, fog and the output are a second pass once all
 * bands are done, so the number of bands does not change the picture. */
typedef struct {
    const PolyList *pl;
    const int *opq, *trn;
    int nO, nT;
    int bandH;
} RasterJob;

static void raster_band(int band, void *user) {
    const RasterJob *j = (const RasterJob *)user;
    int y0 = band * j->bandH, y1 = y0 + j->bandH > sH ? sH : y0 + j->bandH;
    BOOL lastShadow = FALSE;
    int pass, i;

    clear_rows(y0, y1);
    for (pass = 0; pass < 2; pass++) {
        const int *list = pass ? j->trn : j->opq;
        int cnt = pass ? j->nT : j->nO;
        for (i = 0; i < cnt; i++) {
            const Poly *p = &j->pl->poly[list[i]];
            if (((p->attr >> 4) & 3) == 3) {
                BOOL mask = ((p->attr >> 24) & 63) == 0;
                /* a new group of mask polygons starts with a clean stencil buffer */
                if (mask && lastShadow) memset(sStencil + y0 * sW, 0, (size_t)((y1 - y0) * sW));
                lastShadow = !mask;
            }
            raster_polygon(p, &j->pl->vtx[p->v0], y0, y1);
        }
    }
}

static void finish_band(int band, void *user) {
    const RasterJob *j = (const RasterJob *)user;
    int y0 = band * j->bandH, y1 = y0 + j->bandH > sH ? sH : y0 + j->bandH, i;
    if (sRC.disp & D3_EDGE) edge_mark(y0, y1);
    if (sRC.disp & D3_FOG) apply_fog(y0, y1);
    for (i = y0 * sW; i < y1 * sW; i++) {
        sOutColor[i] = (u16)((sColR[i] >> 1) | ((sColG[i] >> 1) << 5) | ((sColB[i] >> 1) << 10));
        sOutAlpha[i] = sColA[i];
    }
}

static void render_list(const PolyList *pl, u32 swapParam) {
    static int opq[POLY_MAX], trn[POLY_MAX];
    int nO = 0, nT = 0, i, bands;
    RasterJob job;

    sRC.disp = gx.disp3dcnt;
    sRC.wbuffer = (swapParam & 2) != 0;
    sRC.debugNoDepth = getenv("RH_NODEPTH") != NULL;
    {
        /* RH_TEX_FILTER=0, 1 or 2 overrides hw_tex_filter, for tests */
        static int env = -2;
        if (env == -2) {
            const char *e = getenv("RH_TEX_FILTER");
            env = e && *e ? (atoi(e) >= 2 ? 2 : atoi(e) != 0) : -1;
        }
        if (env >= 0) hw_tex_filter = env;
        sRC.filter = hw_tex_filter >= 2 ? 2 : hw_tex_filter != 0;
    }
    sRC.eqMargin = sRC.wbuffer ? 0xFF : 0x200;
    sRC.alphaRef = (int)(rreg8(RR_ALPHA_REF) & 31);
    for (i = 0; i < 32; i++) {
        u32 c = rreg16(RR_TOON_TABLE + (u32)i * 2);
        sRC.toon[i][0] = (u8)exp6(c & 31);
        sRC.toon[i][1] = (u8)exp6((c >> 5) & 31);
        sRC.toon[i][2] = (u8)exp6((c >> 10) & 31);
    }
    for (i = 0; i < 32; i++) sRC.texPage[i] = vram_tex_ptr((u32)i << 14);
    for (i = 0; i < 6; i++) sRC.palPage[i] = vram_texpal_ptr((u32)i << 14);

    {
        const char *e = getenv("RH_PICK");
        sPickIdx = -1;
        sPickInfo[0] = 0;
        if (e) {
            int px = atoi(e), py = 0;
            const char *cm = strchr(e, ',');
            if (cm) py = atoi(cm + 1);
            sPickIdx = py * sW + px;
        }
    }

    for (i = 0; i < pl->npoly; i++) {
        if (poly_translucent(&pl->poly[i])) trn[nT++] = i;
        else opq[nO++] = i;
    }
    {
        /* RH_POLYDUMP=N writes the polygon list (polys.txt) and the texture memory (vram_tex.bin)
         * of the first frame rendered from V-blank N on */
        extern long g_gpu3dVblanks;
        const char *e = getenv("RH_POLYDUMP");
        static BOOL dumped;
        if (e && (*e == 'l' || !dumped) && (*e == 'l' || g_gpu3dVblanks >= atol(e))) {
            /* RH_POLYDUMP=last writes every frame, so the files hold the last one */
            dumped = *e != 'l';
            FILE *f = fopen("polys.txt", "w");
            int k, j;
            if (f) {
                for (k = 0; k < pl->npoly; k++) {
                    const Poly *p = &pl->poly[k];
                    fprintf(f, "P %d attr=%08X tex=%08X pltt=%08X nv=%d", k, p->attr, p->tex, p->pltt, p->nv);
                    for (j = 0; j < p->nv; j++) {
                        const SVtx *v = &pl->vtx[p->v0 + j];
                        fprintf(f, " | %d %d %d %d %d %d", v->x, v->y, v->z, v->w, v->tc[0], v->tc[1]);
                    }
                    fprintf(f, "\n");
                }
                fclose(f);
            }
            f = fopen("vram_tex.bin", "wb");
            if (f) {
                for (k = 0; k < 32; k++) {
                    static const u8 zero[0x4000];
                    fwrite(sRC.texPage[k] ? sRC.texPage[k] : zero, 1, 0x4000, f);
                }
                for (k = 0; k < 6; k++) {
                    static const u8 zero2[0x4000];
                    fwrite(sRC.palPage[k] ? sRC.palPage[k] : zero2, 1, 0x4000, f);
                }
                fclose(f);
            }
        }
    }
    sSortList = pl->poly;
    qsort(opq, (size_t)nO, sizeof(int), poly_cmp);
    if (!(swapParam & 1)) qsort(trn, (size_t)nT, sizeof(int), poly_cmp);

    /* several bands per thread, so that one full of polygons does not hold up the others */
    job.pl = pl;
    job.opq = opq;
    job.trn = trn;
    job.nO = nO;
    job.nT = nT;
    bands = hw_parallel_threads() > 1 ? hw_parallel_threads() * 4 : 1;
    if (bands > sH) bands = sH;
    job.bandH = (sH + bands - 1) / bands;
    bands = (sH + job.bandH - 1) / job.bandH;
    hw_parallel_for(bands, raster_band, &job);

    if (sPickIdx >= 0 && sPickInfo[0]) {
        extern long g_gpu3dVblanks;
        const char *e = getenv("RH_POLYDUMP");
        if (e && g_gpu3dVblanks >= atol(e) && g_gpu3dVblanks < atol(e) + 2) fprintf(stderr, "%s\n", sPickInfo);
    }
    hw_parallel_for(bands, finish_band, &job);
    sOutW = sW;
    sOutH = sH;
    sOutTv = pl->tv;
}
#endif /* the rasterizer */

/* tv layout, dual 3D: the swap parameter of each layer's list, and whether it has one */
static u32 sDualParam[2];
static BOOL sDualHave[2];

/* ==================================================================== */
/* Public interface                                                     */
/* ==================================================================== */

void gpu3d_reset(void) {
    int i;
    memset(&gx, 0, sizeof(gx));
#ifndef HW_GPU_EXTERNAL
    gp.ok = FALSE;
#endif
#ifdef HW_GPU_EXTERNAL
    sClipFOk = FALSE;
    sTexFOk = FALSE;
    sTcF[0] = sTcF[1] = 0.0f;
    ext_tables();
    for (i = 0; i < 3; i++)
        if (!sListBuf[i].vtx) sListBuf[i].vtx = sVtxBuf[i];
    for (i = 0; i < 4; i++) sGP[i] = &sGV[i];
    dl_flush();
#endif
    VP_DIRTY();
    mtx_identity(&gx.proj);
    mtx_identity(&gx.pos);
    mtx_identity(&gx.vec);
    mtx_identity(&gx.tex);
    mtx_identity(&gx.clip);
    mtx_identity(&gx.projStack);
    mtx_identity(&gx.texStack);
    for (i = 0; i < 32; i++) {
        mtx_identity(&gx.posStack[i]);
        mtx_identity(&gx.vecStack[i]);
    }
    gx.vpX2 = 255;
    gx.vpY2 = 191;
    gx.pending = 1;
    render_list_own();
    reset_list(sLists[0]);
    reset_list(sLists[1]);
    memset(sOutColor, 0, sizeof(sOutColor));
    memset(sOutAlpha, 0, sizeof(sOutAlpha));
    sOutW = SCR_W;
    sOutH = SCR_H;
    sOutTv = 0;
    sDualHave[0] = sDualHave[1] = FALSE;
#ifndef HW_GPU_EXTERNAL
    out_hand_over();
#endif
}

static u32 read_gxstat(void) {
    u32 v = 0;
    if (gx.boxResult) v |= 1u << 1;
    v |= (u32)(gx.posSP & 31) << 8;
    v |= (u32)(gx.projSP & 1) << 13;
    if (gx.stackError) v |= 1u << 15;
    v |= 1u << 25; /* FIFO less than half full */
    v |= 1u << 26; /* FIFO empty */
    v |= gx.irqMode << 30;
    return v;
}

u32 gpu3d_read32(u32 addr) {
    addr &= ~3u;
    GXS(gxs_read(addr == 0x04000060 ? GXS_RD_DISP : addr < 0x040003C0 ? GXS_RD_RENDER : addr == 0x04000600 ? GXS_RD_STAT
                 : addr == 0x04000604 ? GXS_RD_COUNT : addr == 0x04000610 ? GXS_RD_DOT : addr < 0x04000630 ? GXS_RD_POS
                 : addr < 0x04000640 ? GXS_RD_VEC : addr < 0x04000680 ? GXS_RD_CLIP : GXS_RD_VECMTX));
    if (addr == 0x04000060) {
        return (gx.disp3dcnt & D3_CTRL_MASK) | gx.dispStatus;
    }
    if (addr == 0x04000320) {
        return 46; /* RDLINES_COUNT: renderer never falls behind */
    }
    if (addr >= 0x04000320 && addr < 0x040003C0) {
        return gx.rregs[(addr - 0x04000320) >> 2];
    }
    if (addr == 0x04000600) {
        return read_gxstat();
    }
    if (addr == 0x04000604) {
        const PolyList *pl = sLists[gx.build];
        return (u32)pl->npoly | ((u32)pl->vram << 16);
    }
    if (addr == 0x04000610) {
        return gx.dot1Depth;
    }
    if (addr >= 0x04000620 && addr < 0x04000630) {
        return (u32)gx.posResult[(addr - 0x04000620) >> 2];
    }
    if (addr == 0x04000630) {
        return (u32)(u16)gx.vecResult[0] | ((u32)(u16)gx.vecResult[1] << 16);
    }
    if (addr == 0x04000634) {
        return (u32)(u16)gx.vecResult[2];
    }
    if (addr >= 0x04000640 && addr < 0x04000680) {
        update_clip();
        return (u32)gx.clip.m[(addr - 0x04000640) >> 2];
    }
    if (addr >= 0x04000680 && addr < 0x040006A4) {
        int i = (int)((addr - 0x04000680) >> 2);
        return (u32)gx.vec.m[(i / 3) * 4 + (i % 3)];
    }
    return 0;
}

RT_HOT void gpu3d_write32(u32 addr, u32 val, u32 mask) {
    addr &= ~3u;
    if (addr == 0x04000060) {
        u32 ack = val & mask & (D3_UNDERFLOW | D3_OVERFLOW);
        gx.disp3dcnt = (gx.disp3dcnt & ~mask) | (val & mask);
        gx.disp3dcnt &= D3_CTRL_MASK;
        gx.dispStatus &= ~ack;
        return;
    }
    if (addr >= 0x04000320 && addr < 0x040003C0) {
        u32 *r = &gx.rregs[(addr - 0x04000320) >> 2];
        *r = (*r & ~mask) | (val & mask);
        return;
    }
    GPU3D_CEIL(if (addr >= 0x04000400 && addr < 0x04000600 && addr != 0x04000540) return;)
    if (addr >= 0x04000400 && addr < 0x04000440) {
        GXS(sGs.wFifo++);
        fifo_write(val & mask);
        fifo_irq_check();
        return;
    }
    if (addr >= 0x04000440 && addr < 0x04000600) {
        GXS(sGs.wPort++);
        port_write((u8)((addr - 0x04000400) >> 2), val & mask);
        fifo_irq_check();
        return;
    }
    if (addr == 0x04000600) {
        if (mask & 0xC0000000u) {
            gx.irqMode = (gx.irqMode & ~(mask >> 30)) | ((val & mask) >> 30);
        }
        if (val & mask & 0x8000) {
            gx.stackError = FALSE;
            gx.projSP = 0;
            gx.texSP = 0;
        }
        fifo_irq_check();
        return;
    }
    if (addr == 0x04000610) {
        gx.dot1Depth = ((gx.dot1Depth & ~mask) | (val & mask)) & 0x7FFF;
        return;
    }
}

/* Writes to a command port and to GXFIFO from translated code that worked out the address ahead of
 * time (rt.h, RT_GX_PORT). If the address turns out to be another, the write takes the general
 * path. */
#ifdef _arch_dreamcast
void rt_x9_wr32(u32 a, u32 v);
void gpu3d_port(u32 a, u32 cmd, u32 v) {
    if (RT_UNLIKELY(a != 0x04000400u + 4u * cmd)) {
        rt_x9_wr32(a, v);
        return;
    }
    GPU3D_CEIL(if (cmd != 0x50) return;)
    port_write((u8)cmd, v);
    fifo_irq_check();
}

void gpu3d_fifo(u32 a, u32 v) {
    if (RT_UNLIKELY((a & ~0x3Cu) != 0x04000400u)) {
        rt_x9_wr32(a, v);
        return;
    }
    GPU3D_CEIL(return;)
    fifo_write(v);
    fifo_irq_check();
}
#endif

/* Whether a quad over the unit square (x and y 0 to 1, z 0) would be outside one side of the
 * view under the current matrices. Same arithmetic as for real vertices. For the game's 2D quads
 * (rt_quad_draw). */
BOOL gpu3d_unit_quad_hidden(void) {
    static const s32 corner[4][2] = {{0, 0}, {0, 0x1000}, {0x1000, 0x1000}, {0x1000, 0}};
    int i, all = 0x3F;
#ifdef HW_GPU_EXTERNAL
    update_clip_f();
    for (i = 0; i < 4 && all; i++) {
        float fx = (float)corner[i][0], fy = (float)corner[i][1], c[4], w;
        int oc = 0;
#ifdef GPU3D_FTRV
        xmtrx_apply(fx, fy, 0.0f, c);
#else
        const float *f = sClipF;
        c[0] = fx * f[0] + fy * f[4] + 0.0f * f[8] + f[12];
        c[1] = fx * f[1] + fy * f[5] + 0.0f * f[9] + f[13];
        c[2] = fx * f[2] + fy * f[6] + 0.0f * f[10] + f[14];
        c[3] = fx * f[3] + fy * f[7] + 0.0f * f[11] + f[15];
#endif
        w = c[3];
        if (c[0] < -w) oc |= 1;
        if (c[0] > w) oc |= 2;
        if (c[1] < -w) oc |= 4;
        if (c[1] > w) oc |= 8;
        if (c[2] < -w) oc |= 16;
        if (c[2] > w) oc |= 32;
        all &= oc;
    }
#else
    const s32 *m;
    update_clip();
    m = gx.clip.m;
    for (i = 0; i < 4 && all; i++) {
        CVtx v;
        s32 x = corner[i][0], y = corner[i][1], z = 0;
        int k;
        for (k = 0; k < 4; k++) {
            v.pos[k] = (s32)(((s64)x * m[k] + (s64)y * m[4 + k] + (s64)z * m[8 + k] + (s64)m[12 + k] * 4096) >> 12);
        }
        all &= outcode(&v);
    }
#endif
    return all != 0;
}

/* Sections for the sprite quad code, at instruction cache offsets that none of the hot functions it
 * calls in between use (hw.h, RT_HOT). The Dreamcast linker script puts .sub2.b over the ARM7's
 * memory accessors and .sub2.c over the collecting of port writes, neither of which a quad uses. */
#if defined(_arch_dreamcast) && !defined(RT_NO_HOT) && !defined(GPU3D_QUAD_CHECK)
#define RT_QUADB __attribute__((section(".sub2.b"), noinline))
#define RT_QUADC __attribute__((section(".sub2.c"), noinline))
#else
#define RT_QUADB RT_LATE
#define RT_QUADC RT_LATE
#endif
#ifdef HW_GPU_EXTERNAL
/* Outcode of a clip position with a margin of 2% of w, which covers the rounding of the commands'
 * own arithmetic */
static inline __attribute__((always_inline)) int quad_oc(const float *c) {
    float w = c[3], m = (w < 0.0f ? -w : w) * 0.02f + 1e-3f;
    int oc = 0;
    if (c[0] < -w - m) oc |= 1;
    if (c[0] > w + m) oc |= 2;
    if (c[1] < -w - m) oc |= 4;
    if (c[1] > w + m) oc |= 8;
    if (c[2] < -w - m) oc |= 16;
    if (c[2] > w + m) oc |= 32;
    return oc;
}

/* Whether the quad's four corners, under the current matrices, a translate by q[0..2] and a scale
 * by q[3], q[4], are all outside one side of the view. The matrices are not changed. */
RT_QUADC static BOOL quad_outside(const u32 *q) {
    float tx = (float)(s32)q[0], ty = (float)(s32)q[1], tz = (float)(s32)q[2];
    float o[4], a[4], b[4], d[4];
    int all, k;
    xmtrx_apply(tx, ty, tz, o);
    all = quad_oc(o);
    if (!all) return FALSE;
    xmtrx_apply(tx + (float)(s32)q[3], ty, tz, a);
    all &= quad_oc(a);
    if (!all) return FALSE;
    xmtrx_apply(tx, ty + (float)(s32)q[4], tz, b);
    all &= quad_oc(b);
    if (!all) return FALSE;
    for (k = 0; k < 4; k++) d[k] = a[k] + b[k] - o[k];
    return (all & quad_oc(d)) != 0;
}

/* Draws the quad without running its commands, with the same integer results as mtx_translate
 * and mtx_scale. The matrices are not changed, since the game would pop them anyway. FALSE, with
 * nothing done, if the texture coordinates come from the vertex position. */
RT_QUADB static BOOL quad_direct(const u32 *q) {
    const s32 *pm = gx.pos.m, *jm = gx.proj.m;
    const float k2 = 1.0f / (4096.0f * 4096.0f), k1 = 1.0f / 4096.0f;
    float r[3][4], f[3][4], b[16];
    const GVtx *p[4];
    u32 rgb;
    int i, j;
    if (tex_mode() == 3) return FALSE;
    for (j = 0; j < 4; j++) {
        r[0][j] = (float)(s32)(((s64)pm[j] * (s32)q[3]) >> 12);
        r[1][j] = (float)(s32)(((s64)pm[4 + j] * (s32)q[4]) >> 12);
        r[2][j] = (float)(s32)(mac4((s32)q[0], pm[j], (s32)q[1], pm[4 + j], (s32)q[2], pm[8 + j], pm[12 + j], 4096) >> 12);
    }
    for (i = 0; i < 16; i++) b[i] = (float)jm[i];
    for (i = 0; i < 3; i++) {
        const float *ar = r[i];
        float k = i < 2 ? k2 : k1;
        for (j = 0; j < 4; j++) f[i][j] = (ar[0] * b[j] + ar[1] * b[4 + j] + ar[2] * b[8 + j] + ar[3] * b[12 + j]) * k;
    }
    gx.polyAttr = gx.polyAttrNext;
    gx.primType = 1;
    gx.stripOdd = FALSE;
    gx.stripPrevOk = FALSE;
    gx.inBegin = TRUE;
    rgb = ((u32)sC8[gx.color[0]] << 16) | ((u32)sC8[gx.color[1]] << 8) | sC8[gx.color[2]];
    for (i = 0; i < 4; i++) {
        GVtx *v = sGP[i];
        float fx = (i == 2 || i == 3) ? 4096.0f : 0.0f, fy = (i == 1 || i == 2) ? 4096.0f : 0.0f;
        cmd_texcoord(q[5 + i]);
        for (j = 0; j < 4; j++) v->c[j] = fx * f[0][j] + fy * f[1][j] + f[2][j];
        v->rgb = rgb;
        v->s = sTcF[0];
        v->t = sTcF[1];
        vertex_finish_f(v);
        p[i] = v;
    }
    emit_or_drop(p, 4, FALSE);
    gx.primCount = 0;
    gx.vtx[0] = 4096;
    gx.vtx[1] = 0;
    gx.vtx[2] = 0;
    gx.posStack[gx.posSP & 31] = gx.pos;
    gx.vecStack[gx.posSP & 31] = gx.vec;
    return TRUE;
}
#endif

RT_LATE static BOOL quad_cmds(const u32 *q, BOOL cull);

/* Runs rt_quad_draw's 17 or 18 port writes as one call, without collecting the parameters or
 * checking the interrupt after each. q: x, y, depth, the two scales, the four texture coordinate
 * words. FALSE, with nothing done, while another command still waits for parameters. */
RT_QUADB BOOL gpu3d_quad(const u32 *q, BOOL cull) {
    GPU3D_CEIL(return TRUE;)
#if defined(HW_GPU_EXTERNAL) && !defined(GPU3D_QUAD_CHECK)
    if (gx.portHave || gx.portNeed || gx.fifoNeed) return FALSE;
    if (cull && (gx.mtxMode == 1 || gx.mtxMode == 2) && gx.posSP < 31) {
        update_clip_f();
        if (quad_outside(q)) {
            /* the push would have left this in the stack; the pop undoes the rest */
            gx.posStack[gx.posSP & 31] = gx.pos;
            gx.vecStack[gx.posSP & 31] = gx.vec;
            fifo_irq_check();
            return TRUE;
        }
        if (quad_direct(q)) {
            fifo_irq_check();
            return TRUE;
        }
    }
#endif
    return quad_cmds(q, cull);
}

/* Draws the quad by its commands: always on the PC and with GPU3D_QUAD_CHECK, otherwise only when
 * gpu3d_quad could not take a shortcut. */
RT_LATE static BOOL quad_cmds(const u32 *q, BOOL cull) {
    static const u32 vtx[4] = {0, 0x10000, 0x10040, 0x40};
    u32 p[3];
    int i;
#ifdef HW_GPU_EXTERNAL
    float base[16], depA = 0.0f, depB = 0.0f;
    BOOL depOk = FALSE, fast;
#ifdef GPU3D_QUAD_CHECK
    static __typeof__(gx) cG0, cGA;
    static GVtx cGv0[4], cGvA[4], *cGp0[4];
    static Poly cPA;
    static HwVtx cHA[4];
    static float cTc[2], cWmin, cWmax;
    static int cNp, cNv, cVr, cNcls, cNpA, cNvA, cVrA;
    BOOL cDid = FALSE;
#endif
#endif
    if (gx.portHave || gx.portNeed || gx.fifoNeed) return FALSE;
#ifdef HW_GPU_EXTERNAL
    fast = cull && (gx.mtxMode == 1 || gx.mtxMode == 2) && gx.posSP < 31;
    if (fast) {
        update_clip_f();
        if (quad_outside(q)) {
            /* the push would have left this in the stack; the pop undoes the rest */
            gx.posStack[gx.posSP & 31] = gx.pos;
            gx.vecStack[gx.posSP & 31] = gx.vec;
            fifo_irq_check();
            return TRUE;
        }
#ifdef GPU3D_QUAD_CHECK
        {
            PolyList *pl = sLists[gx.build];
            cNp = pl->npoly; cNv = pl->nvtx; cVr = pl->vram; cWmin = pl->wmin; cWmax = pl->wmax; cNcls = pl->ncls;
            memcpy(&cG0, &gx, sizeof gx);
            memcpy(cGv0, sGV, sizeof sGV);
            for (i = 0; i < 4; i++) cGp0[i] = sGP[i];
            cTc[0] = sTcF[0]; cTc[1] = sTcF[1];
            cDid = quad_direct(q);
            if (cDid) {
                memcpy(&cGA, &gx, sizeof gx);
                for (i = 0; i < 4; i++) cGvA[i] = *sGP[i];
                cNpA = pl->npoly; cNvA = pl->nvtx; cVrA = pl->vram;
                if (cNpA > cNp) {
                    cPA = pl->poly[cNp];
                    if (cNv + 4 <= GPU3D_VTX_MAX) memcpy(cHA, &pl->vtx[cNv], sizeof cHA);
                }
                memcpy(&gx, &cG0, sizeof gx);
                memcpy(sGV, cGv0, sizeof sGV);
                for (i = 0; i < 4; i++) sGP[i] = cGp0[i];
                sTcF[0] = cTc[0]; sTcF[1] = cTc[1];
                pl->npoly = cNp; pl->nvtx = cNv; pl->vram = cVr; pl->wmin = cWmin; pl->wmax = cWmax; pl->ncls = cNcls;
                sDepGen = sClipGen - 1;
            }
        }
#else
        if (quad_direct(q)) {
            fifo_irq_check();
            return TRUE;
        }
#endif
        memcpy(base, sClipF, sizeof base);
        depA = sDepA;
        depB = sDepB;
        depOk = sDepOk;
    }
#endif
    p[0] = 0;
    gx_exec(0x11, p);
    gx_exec(0x1C, q);
    p[0] = q[3];
    p[1] = q[4];
    p[2] = 0x1000;
    gx_exec(0x1B, p);
#ifdef HW_GPU_EXTERNAL
    if (fast || !cull || !gpu3d_unit_quad_hidden()) {
#else
    if (!cull || !gpu3d_unit_quad_hidden()) {
#endif
        p[0] = 1;
        gx_exec(0x40, p);
        for (i = 0; i < 4; i++) {
            gx_exec(0x22, &q[5 + i]);
            gx_exec(0x24, &vtx[i]);
        }
        p[0] = 0;
        gx_exec(0x41, p);
    }
    p[0] = 1;
    gx_exec(0x12, p);
#ifdef HW_GPU_EXTERNAL
    if (fast) {
        /* The pop has restored the matrices, so the earlier clip matrix is valid again and the next
         * quad need not rebuild it. */
        memcpy(sClipF, base, sizeof base);
        xmtrx_load(sClipF);
        sDepA = depA;
        sDepB = depB;
        sDepOk = depOk;
        sClipGen++;
        sClipFOk = TRUE;
    }
#ifdef GPU3D_QUAD_CHECK
    if (fast && cDid) {
        /* the arithmetic was undone and the commands have run: the two must agree */
        static u32 nChk, nState, nVtx, nPix, nPoly, nUv;
        PolyList *pl = sLists[gx.build];
        BOOL bad = FALSE;
        cGA.clipDirty = gx.clipDirty;
        if (memcmp(&cGA, &gx, sizeof gx)) { nState++; bad = TRUE; }
        for (i = 0; i < 4; i++) {
            const GVtx *a = &cGvA[i], *b = sGP[i];
            if (a->oc != b->oc || a->rgb != b->rgb || a->s != b->s || a->t != b->t || memcmp(a->c, b->c, sizeof a->c)) { nVtx++; bad = TRUE; break; }
        }
        if (cNpA - cNp != pl->npoly - cNp || cNvA != pl->nvtx || cVrA != pl->vram) { nPoly++; bad = TRUE; }
        else if (pl->npoly > cNp) {
            const Poly *a = &cPA, *b = &pl->poly[cNp];
            if (a->attr != b->attr || a->tex != b->tex || a->pltt != b->pltt || a->v0 != b->v0 || a->nv != b->nv ||
                a->front != b->front || a->tvVp != b->tvVp || a->cls != b->cls || a->ymin != b->ymin || a->ymax != b->ymax) { nPoly++; bad = TRUE; }
            for (i = 0; i < 4 && i < b->nv; i++) {
                const HwVtx *x = &cHA[i], *y = &pl->vtx[cNv + i];
                if (x->x != y->x || x->y != y->y) { nPix++; bad = TRUE; break; }
                if (x->u != y->u || x->v != y->v || x->z != y->z || x->argb != y->argb || x->d != y->d) { nUv++; bad = TRUE; break; }
            }
        }
        if (bad && nState + nVtx + nPix + nPoly + nUv <= 8) {
            int off = 0;
            while (off < (int)sizeof gx && ((const u8 *)&cGA)[off] == ((const u8 *)&gx)[off]) off++;
            printf("quadcheck: differs: gx at %d of %d, c %g %g %g %g / %g %g %g %g\n", off, (int)sizeof gx,
                   cGvA[2].c[0], cGvA[2].c[1], cGvA[2].c[2], cGvA[2].c[3], sGP[2]->c[0], sGP[2]->c[1], sGP[2]->c[2], sGP[2]->c[3]);
        }
        if (++nChk % 20000 == 0 || nChk == 500)
            printf("quadcheck: %u quads, state %u vertices %u pixels %u polygons %u others %u\n", nChk, nState, nVtx, nPix, nPoly, nUv);
    }
#endif
#endif
    fifo_irq_check();
    return TRUE;
}

/* Runs n one-parameter commands, as their port writes would, in one call: the state a sprite's
 * drawer sets before its quads. FALSE, with nothing done, while a command waits for parameters. */
RT_QUADC BOOL gpu3d_cmds1(const u8 *cmd, const u32 *v, int n) {
    int i;
    GPU3D_CEIL(return TRUE;)
    if (gx.portHave || gx.portNeed || gx.fifoNeed) return FALSE;
    for (i = 0; i < n; i++) gx_exec(cmd[i], &v[i]);
    gx.portCmd = cmd[n - 1];
    gx.portParam[0] = v[n - 1];
    fifo_irq_check();
    return TRUE;
}

/* Set while gpu3d_cmd_words runs. Its block is made for that one call (g3d_interp.c's queue), not a
 * display list in the game's memory, so it is not looked up in the replay table. */
static BOOL sNotList;
void gpu3d_cmd_words(const u32 *w, u32 n) {
    sNotList = TRUE;
    gpu3d_fifo_words(w, n);
    sNotList = FALSE;
}

/* A block of GXFIFO words (a DMA). Commands read their parameters in place; one whose parameters
 * run past the block goes through fifo_write like single writes. */
void gpu3d_fifo_words(const u32 *w, u32 n) {
    u32 k = 0;
    if (!n) return;
    GPU3D_CEIL(return;)
    GXS(sGs.nBlk++; sGs.wBlk += n; if (n < 8) { sGs.nBlkU8++; sGs.wBlkU8 += n; } else if (n < 64) { sGs.nBlkU64++; sGs.wBlkU64 += n; });
#if defined(HW_GPU_EXTERNAL) && !defined(GPU3D_NO_DL) /* GPU3D_NO_DL: always decode */
    /* finish a command begun before the block: the list starts after it */
    while (gx.fifoNeed) {
        fifo_write(*w++);
        if (!--n) {
            fifo_irq_check();
            return;
        }
    }
#ifdef GPU3D_DL_CHECK
    static __typeof__(gx) g0, g1;
    static GVtx gv0[4], gv1[4];
    static int chk, bad;
    int gp0[4], gp1[4], i;
    float tc0[2], tc1[2];
    PolyList *pl = sLists[gx.build];
    int np0 = pl->npoly, nv0 = pl->nvtx, vr0 = pl->vram, np1 = 0, nv1 = 0, vr1 = 0;
    u32 sa1 = 0, sb1 = 0;
    chk = 0;
    if (n >= DL_MIN && !gx.fifoNeed && !sNotList) {
        g0 = gx;
        memcpy(gv0, sGV, sizeof sGV);
        for (i = 0; i < 4; i++) gp0[i] = (int)(sGP[i] - sGV);
        tc0[0] = sTcF[0]; tc0[1] = sTcF[1];
        if (dl_try(w, n)) {
            g1 = gx;
            memcpy(gv1, sGV, sizeof sGV);
            for (i = 0; i < 4; i++) gp1[i] = (int)(sGP[i] - sGV);
            tc1[0] = sTcF[0]; tc1[1] = sTcF[1];
            np1 = pl->npoly; nv1 = pl->nvtx; vr1 = pl->vram;
            dl_sum((const u32 *)&pl->poly[np0], (u32)((np1 - np0) * sizeof(Poly) / 4), &sa1, &sb1);
            { u32 x, y; dl_sum((const u32 *)&pl->vtx[nv0], (u32)((nv1 - nv0) * sizeof(pl->vtx[0]) / 4), &x, &y); sa1 ^= x * 3; sb1 ^= y * 5; }
            gx = g0;
            memcpy(sGV, gv0, sizeof sGV);
            for (i = 0; i < 4; i++) sGP[i] = &sGV[gp0[i]];
            sTcF[0] = tc0[0]; sTcF[1] = tc0[1];
            pl->npoly = np0; pl->nvtx = nv0; pl->vram = vr0;
            sClipFOk = FALSE; sTexFOk = FALSE; VP_DIRTY();
            chk = 1;
        }
    }
#else
#ifdef GPU3D_DL_STATS
    {
        static u32 st[6], cnt, last;
        st[5] = sDlReplayed;
        extern long g_gpu3dVblanks;
        int kind = n < DL_MIN ? (n < 8 ? 0 : 1) : gx.fifoNeed ? 2 : 3;
        st[kind] += n;
        if (kind == 3) {
            DlEntry *e = &sDl[dl_slot(w, n)];
            if (e->no && e->src == w && e->n == n) st[4] += n;
        }
        cnt++;
        if (g_gpu3dVblanks >= last + 600) {
            last = g_gpu3dVblanks;
            printf("dlstats: pool %u of %u words; ", sDlUsed, (u32)DL_POOL);
            printf("dlstats: calls %u words: under8 %u under64 %u midcmd %u long %u (of which not replayable %u), replayed %u\n",
                   cnt, st[0], st[1], st[2], st[3], st[4], st[5]);
            printf("dlstats: run vertices %u in %u runs (%u in runs under 6), skipped %u; rejects %d %d %d %d %d %d\n",
                   sDlVerts, sDlRuns, sDlSmall, sDlSkipped, g_rejectCount[0], g_rejectCount[1], g_rejectCount[2],
                   g_rejectCount[3], g_rejectCount[4], g_rejectCount[5]);
            sDlVerts = sDlRuns = sDlSmall = sDlSkipped = 0;
            memset(g_rejectCount, 0, sizeof g_rejectCount);
            memset(st, 0, sizeof st);
            sDlReplayed = 0;
            cnt = 0;
        }
    }
#endif
    if (n >= DL_MIN && !gx.fifoNeed && !sNotList && dl_try(w, n)) {
#ifdef GPU3D_DL_STATS
        sDlReplayed += n;
#endif
        fifo_irq_check();
        return;
    }
#endif
#endif
    while (k < n) {
        u32 pack;
        int left;
        if (gx.fifoNeed) { /* fifo_advance leaves packLeft at 0 unless parameters are due */
            fifo_write(w[k++]);
            continue;
        }
        pack = w[k++];
        /* zero bytes are NOPs, so nothing is left to do once the rest of the word is 0 */
        for (left = 4; pack;) {
            u8 cmd = (u8)pack;
            int np;
            const u32 *p = &w[k];
            pack >>= 8;
            left--;
            /* the commands of every vertex are handled here, to save the call of gx_exec */
#ifdef RT_NATIVE_CHECK
            if (RT_UNLIKELY(gpu3d_exec_tap != NULL)) goto generic; /* check every command */
#endif
            switch (cmd) {
            case 0x20:
                if (k + 1 > n) goto part;
                k++;
                set_color15(p[0]);
                continue;
            case 0x22:
                if (k + 1 > n) goto part;
                k++;
                cmd_texcoord(p[0]);
                continue;
            case 0x23:
                if (k + 2 > n) goto part;
                k += 2;
                gx.vtx[0] = (s16)(p[0] & 0xFFFF);
                gx.vtx[1] = (s16)(p[0] >> 16);
                gx.vtx[2] = (s16)(p[1] & 0xFFFF);
                goto vtx;
            case 0x25:
                if (k + 1 > n) goto part;
                k++;
                gx.vtx[0] = (s16)(p[0] & 0xFFFF);
                gx.vtx[1] = (s16)(p[0] >> 16);
                goto vtx;
            case 0x26:
                if (k + 1 > n) goto part;
                k++;
                gx.vtx[0] = (s16)(p[0] & 0xFFFF);
                gx.vtx[2] = (s16)(p[0] >> 16);
                goto vtx;
            case 0x27:
                if (k + 1 > n) goto part;
                k++;
                gx.vtx[1] = (s16)(p[0] & 0xFFFF);
                gx.vtx[2] = (s16)(p[0] >> 16);
                goto vtx;
            case 0x28:
                if (k + 1 > n) goto part;
                k++;
                gx.vtx[0] = (s16)(gx.vtx[0] + sx10(p[0]));
                gx.vtx[1] = (s16)(gx.vtx[1] + sx10(p[0] >> 10));
                gx.vtx[2] = (s16)(gx.vtx[2] + sx10(p[0] >> 20));
                goto vtx;
            default: break;
            }
#ifdef RT_NATIVE_CHECK
        generic:
#endif
            np = cmd_params(cmd);
            if (np <= 0) {
                if (np == 0) gx_exec(cmd, gx.fifoParam);
                continue;
            }
            if (k + (u32)np <= n) {
                k += (u32)np;
                gx_exec(cmd, p);
                continue;
            }
            goto part2;
        vtx:
            GXS(sGs.cmd[cmd]++);
            vertex_submit_in();
            continue;
        part:
            np = cmd_params(cmd);
        part2:
            gx.packCmds = pack;
            gx.packLeft = left;
            gx.fifoCmd = cmd;
            gx.fifoNeed = np;
            gx.fifoHave = 0;
            break;
        }
    }
#if defined(HW_GPU_EXTERNAL) && !defined(GPU3D_NO_DL) && defined(GPU3D_DL_CHECK)
    if (chk && bad < 40) {
        u32 sa = 0, sb = 0, x, y;
        const u8 *pa = (const u8 *)&gx, *pb = (const u8 *)&g1;
        int off = -1, k2;
        dl_sum((const u32 *)&pl->poly[np0], (u32)((pl->npoly - np0) * sizeof(Poly) / 4), &sa, &sb);
        dl_sum((const u32 *)&pl->vtx[nv0], (u32)((pl->nvtx - nv0) * sizeof(pl->vtx[0]) / 4), &x, &y); sa ^= x * 3; sb ^= y * 5;
        for (k2 = 0; k2 < (int)sizeof gx; k2++) if (pa[k2] != pb[k2]) { off = k2; break; }
        if (off >= 0 || pl->npoly != np1 || pl->nvtx != nv1 || pl->vram != vr1 || sa != sa1 || sb != sb1 ||
            memcmp(gv1, sGV, sizeof sGV) || memcmp(tc1, sTcF, sizeof tc1)) {
            for (i = 0; i < 4; i++) if (gp1[i] != (int)(sGP[i] - sGV)) break;
            printf("dlcheck: n %u gxoff %d (of %d) poly %d/%d vtx %d/%d vram %d/%d sums %d gv %d tc %d gp %d\n", n, off, (int)sizeof gx,
                   np1 - np0, pl->npoly - np0, nv1 - nv0, pl->nvtx - nv0, vr1 - vr0, pl->vram - vr0, sa != sa1 || sb != sb1,
                   memcmp(gv1, sGV, sizeof sGV) != 0, memcmp(tc1, sTcF, sizeof tc1) != 0, i);
            bad++;
        }
    }
    {
        static u32 nChk;
        if (chk && ++nChk % 20000 == 0)
            printf("dlcheck: %u replays checked, %d differed, %u vertices skipped\n", nChk, bad, sDlSkipped);
    }
#endif
    fifo_irq_check();
}

long g_gpu3dVblanks; /* V-blank count, i.e. the frame number */

/* TRUE when a swap took effect, so there is a new list to render */
BOOL gpu3d_vblank(void) {
    BOOL swapped = gx.swapPending;
    g_gpu3dVblanks++;
    gxs_frame();
    if (swapped) {
        gx.swapPending = FALSE;
        sRenderFrom = gx.pending;
        sRenderParam = gx.swapParam;
        sRenderPending = TRUE;
    }
    fifo_irq_check();
    return swapped;
}

#ifndef HW_GPU_EXTERNAL
static void render_dual(const PolyList *pl, u32 param) {
    int layer = (pl->tv & HW_TV_LAYER1) ? 1 : 0;
    copy_list(&sDual[layer], pl);
    sDualParam[layer] = param;
    sDualHave[layer] = TRUE;
    fit_viewport(&sDual[layer ^ 1]); /* it may be from before a change of hw_tv_scale */
    if (sDualHave[0]) render_list(&sDual[0], sDualParam[0]);
    if (sDualHave[1]) {
        sKeepColor = sDualHave[0];
        render_list(&sDual[1], sDualParam[1]);
        sKeepColor = FALSE;
    }
    sOutTv = pl->tv;
}
#endif

#ifndef HW_GPU_EXTERNAL
/* ---- Hardware renderer (hw.h) ---- */
const HwAccel *hw_accel;
static void ip_frame(const HwAccel3d *f, const PolyList *pl, BOOL dual);
static void ip_reset(void);
static u32 sSerial;     /* 3D frames rendered or handed over */
static BOOL sOutStale;  /* the backend has the frame shown, sOutColor does not (read3d) */

u32 gpu3d_serial(void) { return sSerial; }

/* Brings sOutColor and sOutAlpha up to the frame shown. */
static void out_fresh(void) {
    if (sOutStale && hw_accel) hw_accel->read3d(hw_accel->user, sSerial, sOutColor, sOutAlpha, sOutW, sOutH);
    sOutStale = FALSE;
}

/* Hands sOutColor and sOutAlpha to the backend as the frame shown. */
static void out_hand_over(void) {
    if (!hw_accel) return;
    sSerial++;
    hw_accel->load3d(hw_accel->user, sSerial, sOutTv, sOutColor, sOutAlpha, sOutW, sOutH);
    sOutStale = FALSE;
}

void hw_accel_set(const HwAccel *a) {
    if (a == hw_accel) return;
    ip_reset();
    out_fresh();
    hw_accel = a;
    out_hand_over();
}

static void accel_list(HwAccelList *o, const PolyList *pl, u32 param, BOOL keep) {
    o->poly = pl->poly;
    o->vtx = pl->vtx;
    o->sub = pl->subOk ? &pl->sub[0][0] : NULL;
    o->npoly = pl->npoly;
    o->nvtx = pl->nvtx;
    o->swapParam = param;
    o->keepColor = keep;
    o->prev = NULL;
    o->cut = FALSE;
}

/* Hands the list to the backend. Dual 3D lists are kept and drawn together, as in render_dual. */
static void accel_render(PolyList *pl, u32 param) {
    HwAccel3d f;
    memset(&f, 0, sizeof f);
    if (pl->tv & HW_TV_DUAL) {
        int layer = (pl->tv & HW_TV_LAYER1) ? 1 : 0;
        copy_list(&sDual[layer], pl);
        sDualParam[layer] = param;
        sDualHave[layer] = TRUE;
        fit_viewport(&sDual[layer ^ 1]);
        if (sDualHave[0]) accel_list(&f.list[f.nlist++], &sDual[0], sDualParam[0], FALSE);
        if (sDualHave[1]) accel_list(&f.list[f.nlist++], &sDual[1], sDualParam[1], sDualHave[0]);
    } else {
        sDualHave[0] = sDualHave[1] = FALSE;
        accel_list(&f.list[f.nlist++], pl, param, FALSE);
    }
    f.tv = pl->tv;
    f.w = pl->tv ? HW_TV_FRAME_W(pl->tv) : SCR_W;
    f.h = pl->tv ? HW_TV_H : SCR_H;
    f.scale = sScale;
    f.disp3dcnt = gx.disp3dcnt;
    f.rregs = gx.rregs;
    f.serial = ++sSerial;
    hw_accel->render3d(hw_accel->user, &f);
    sOutW = sW;
    sOutH = sH;
    sOutTv = pl->tv;
    sOutStale = TRUE;
    ip_frame(&f, pl, (pl->tv & HW_TV_DUAL) != 0);
}
#endif

#ifndef HW_GPU_EXTERNAL
/* ==================================================================== */
/* Frame interpolation (hw.h, hw_interp)                                */
/* ==================================================================== */

/*
 * Frame interpolation. The game draws its 3D 30 times a second. At a higher display rate each
 * polygon moves from its place in the previous list to its own. Polygons are found again by their
 * model-space vertices, kind and texture, and instances of one model are told apart by order and
 * place. The vertices are interpolated before culling and clipping.
 *
 * Textures, colors and registers are always the latest list's. New polygons are drawn where they
 * are. After a jump (a camera cut, another scene) nothing is interpolated.
 *
 * The 3D trails the 2D by the time between two lists, normally two V-blanks. Lists more than
 * IP_SPAN_MAX V-blanks apart are not interpolated.
 */

#define IP_SPAN_MAX 4
#define IP_HASH 16384 /* a power of two, twice IP_SRC_MAX */
#define IP_MOVE_MAX 0.5   /* NDC (the screen is 2 across); further: not matched */
#define IP_CUT_MOVE 0.25  /* if most matched polygons move further than this, it is a cut */
#define IP_MOVED (-2)

/* The last two lists of a layer. Slot 0 is the only one used without dual 3D. */
typedef struct {
    IpSrc *src[2];
    int n[2];
    long vb[2];     /* the V-blank each was rendered at */
    u32 tv[2];
    int cur;        /* src[cur] is the latest list (B), src[cur ^ 1] the one before (A) */
    int have;       /* lists held, 0 to 2 */
    BOOL lerp;      /* interpolate from A to B */
    BOOL flat;      /* B is all 2D (ip_flat) */
    int *match;     /* for each polygon of B: its index in A, IP_MOVED or -1 (ip_match) */
    s32 (*delta)[4]; /* for IP_MOVED: how far it moved, in clip space */
    u32 swapParam;
    BOOL keepColor;
} IpSlot;

static IpSlot sIp[2];
static struct {
    BOOL ok;        /* f and its slots can be interpolated */
    BOOL dual;      /* the last list was dual 3D */
    HwAccel3d f;
    int slot[2];    /* the slot of each f.list[i] */
    u32 rregs[RR_SIZE / 4];
    BOOL shown;     /* the backend shows an interpolated frame */
    double alpha[2];
    u32 drawnSerial;
} sIpF;
static PolyList sIpList[2];
static float sIpPrev[2][GPU3D_VTX_MAX][2]; /* hw_motion: the vertices in the previous picture */
static struct {
    BOOL ok;
    long vb;      /* the V-blank of the list shown, and how far towards it */
    double alpha;
} sIpShown[2];   /* hw_motion: the picture each slot showed last */
static u8 sIpUsed[IP_SRC_MAX];
static float sIpC[2][IP_SRC_MAX][2]; /* centres of A's and B's polygons in NDC; x > 1e8: none */
static int sIpOrd[IP_SRC_MAX];       /* A's polygons grouped by key, in list order within each */
typedef struct {
    u32 key;
    int start, count, seen; /* A's polygons of the key are sIpOrd[start..]; seen counts B's */
    BOOL used;
} IpBucket;
static IpBucket sIpHash[IP_HASH];

static u32 ip_mix(u32 h, u32 v) {
    h ^= v + 0x9E3779B9u + (h << 6) + (h >> 2);
    return h;
}

static void ip_record(PolyList *pl, const CVtx *const *in, int n) {
    IpSrc *s;
    u32 h;
    int i;
    if (!pl->ip) {
        pl->ip = (IpSrc *)malloc(sizeof(IpSrc) * IP_SRC_MAX);
        if (!pl->ip) {
            pl->ipAll = FALSE;
            return;
        }
        pl->nip = 0;
    }
    if (pl->nip >= IP_SRC_MAX || n > 4) {
        pl->ipAll = FALSE;
        return;
    }
    s = &pl->ip[pl->nip++];
    s->attr = gx.polyAttr;
    s->tex = gx.texParam;
    s->pltt = gx.pltt;
    s->dot1 = gx.dot1Depth;
    s->n = (u8)n;
    s->tvVp = (u8)(gx.tvVp ? hw_tv_scale : 0);
    s->vpTv = (u8)(gx.tvVp != 0);
    s->vp[0] = (s16)(gx.tvVp ? gx.tvX1 : gx.vpX1);
    s->vp[1] = (s16)(gx.tvVp ? gx.tvY1 : gx.vpY1);
    s->vp[2] = (s16)(gx.tvVp ? gx.tvX2 : gx.vpX2);
    s->vp[3] = (s16)(gx.tvVp ? gx.tvY2 : gx.vpY2);
    /* the kind: vertex count, polygon mode (bits 4-5), translucent depth, 1-dot and depth equal */
    h = ip_mix((u32)n * 0x51ED27u, s->attr & 0x6830u);
    for (i = 0; i < n; i++) {
        cv_copy(&s->v[i], in[i]);
        h = ip_mix(h, sEmitKey[i]);
    }
    if (((s->tex >> 26) & 7) == 0) {
        /* Without a texture, the texture registers still hold an earlier polygon's values, so they
         * are left out of the keys. */
        s->key2 = s->key1 = ip_mix(h, 0);
    } else {
        /* repeat, flip, size, format, transparent colour 0, coordinate mode */
        s->key2 = ip_mix(h, s->tex & 0xFFFF0000u);
        h = ip_mix(ip_mix(s->key2, s->tex & 0xFFFFu), s->pltt);
        /* The coordinates tell apart a character's cells, which are the same quad on the same
         * texture. */
        for (i = 0; i < n; i++) h = ip_mix(ip_mix(h, (u32)s->v[i].tc[0]), (u32)s->v[i].tc[1]);
        s->key1 = h;
    }
    memcpy(s->anc, sIpAnchor, sizeof s->anc);
}

/* A polygon's centre in NDC; x > 1e8 if it is behind the eye */
static void ip_centre(const IpSrc *s, float *c) {
    double x = 0, y = 0, w = 0;
    int i;
    for (i = 0; i < s->n; i++) {
        x += s->v[i].pos[0];
        y += s->v[i].pos[1];
        w += s->v[i].pos[3];
    }
    if (w <= 0.0) {
        c[0] = 1e9f;
        c[1] = 0.0f;
        return;
    }
    c[0] = (float)(x / w);
    c[1] = (float)(y / w);
}

static float ip_dist(const float *a, const float *b) {
    float dx, dy;
    if (a[0] > 1e8f || b[0] > 1e8f) return (a[0] > 1e8f && b[0] > 1e8f) ? 0.0f : 1e9f;
    dx = a[0] - b[0];
    dy = a[1] - b[1];
    return sqrtf(dx * dx + dy * dy);
}

static IpBucket *ip_find(u32 key, BOOL add) {
    u32 i = (key * 0x9E3779B1u) >> 18; /* 14 bits: IP_HASH */
    for (;;) {
        IpBucket *b = &sIpHash[i & (IP_HASH - 1)];
        if (!b->used) {
            if (!add) return NULL;
            b->used = TRUE;
            b->key = key;
            b->start = b->count = b->seen = 0;
            return b;
        }
        if (b->key == key) return b;
        i++;
    }
}

/* Indexes A's polygons by their keys. */
static void ip_index(const u32 *key, int na) {
    int i, at = 0;
    memset(sIpHash, 0, sizeof sIpHash);
    for (i = 0; i < na; i++) ip_find(key[i], TRUE)->count++;
    for (i = 0; i < IP_HASH; i++) {
        if (!sIpHash[i].used) continue;
        sIpHash[i].start = at;
        at += sIpHash[i].count;
        sIpHash[i].count = 0;
    }
    for (i = 0; i < na; i++) {
        IpBucket *b = ip_find(key[i], FALSE);
        sIpOrd[b->start + b->count++] = i;
    }
}

/* Matches B's polygon i, of key k0, to one of A's with that key: the one at the same place in their
 * order if it is about where i is, else the nearest unmatched one around that place. Returns -1 if
 * it is further than maxMove. */
static int ip_pick(u32 k0, int i, float maxMove) {
    IpBucket *k = ip_find(k0, FALSE);
    int o, j, lo, hi, best = -1, ord = -1;
    float bestD = 1e30f, ordD = 1e30f;
    if (!k) return -1;
    o = k->seen++;
    if (o < k->count && !sIpUsed[sIpOrd[k->start + o]]) {
        ord = sIpOrd[k->start + o];
        ordD = ip_dist(sIpC[0][ord], sIpC[1][i]);
        if (ordD <= 0.01f) return ordD <= maxMove ? ord : -1;
    }
    lo = o - 24 < 0 ? 0 : o - 24;
    hi = o + 24 > k->count ? k->count : o + 24;
    for (j = lo; j < hi; j++) {
        int a = sIpOrd[k->start + j];
        float d;
        if (sIpUsed[a]) continue;
        d = ip_dist(sIpC[0][a], sIpC[1][i]);
        if (d < bestD) {
            bestD = d;
            best = a;
        }
    }
    if (ord >= 0 && ordD <= bestD * 1.5f + 0.005f) {
        best = ord;
        bestD = ordD;
    }
    return best >= 0 && bestD <= maxMove ? best : -1;
}

/* Objects: polygons drawn under one matrix share the place of the model's origin (IpSrc.anc).
 * Each object of B is paired with at most one of A, nearest first, and polygons are only matched
 * inside a pair. Otherwise identical enemies swap cells. */
typedef struct {
    s32 anc[4];
    float c[3];       /* the origin in NDC and its depth; cOk FALSE: behind the eye */
    BOOL cOk;
    int pair;         /* the other list's object, or -1 */
    int cell;         /* A: its cell of the pairing grid */
    int start, count; /* B: its matched polygons are sIpGM[start..], in list order */
    int fill, total;
} IpGroup;
#define IP_GROUP_SMALL 32 /* polygons at most: a character, an enemy, a model part */
#define IP_PAIR_MAX (IP_SRC_MAX * 8)
#define IP_CELL ((float)IP_MOVE_MAX) /* cell of the pairing grid; further: a new object */
typedef struct {
    float d;
    int b, a;
} IpPair;
static IpGroup sIpGroup[2][IP_SRC_MAX];
static int sIpNg[2];
static int sIpGroupOf[2][IP_SRC_MAX];
static int sIpGH[IP_HASH]; /* hash table by origin: group + 1, or 0 for none */
static int sIpGM[IP_SRC_MAX];
static int sIpCellOrd[IP_SRC_MAX]; /* A's objects by grid cell */
static u32 sIpKey[IP_SRC_MAX];
static IpPair *sIpPairs;

static u32 ip_anc_hash(const s32 *a) {
    return ip_mix(ip_mix(ip_mix(ip_mix(0x2545F491u, (u32)a[0]), (u32)a[1]), (u32)a[2]), (u32)a[3]);
}

/* Converts a clip-space point to NDC. FALSE behind the eye. */
static BOOL ip_ndc(const s32 *p, float *c) {
    if (p[3] <= 0) return FALSE;
    c[0] = (float)p[0] / (float)p[3];
    c[1] = (float)p[1] / (float)p[3];
    return TRUE;
}

/* Groups list t's polygons by object: sIpGroupOf[t][i], or -1 when the table is full. */
static void ip_groups(int t, const IpSrc *p, int n) {
    int i, ng = 0;
    memset(sIpGH, 0, sizeof sIpGH);
    for (i = 0; i < n; i++) {
        u32 h = ip_anc_hash(p[i].anc);
        int k, g = -1;
        for (k = 0; k < IP_HASH; k++, h++) {
            int *e = &sIpGH[h & (IP_HASH - 1)];
            if (*e == 0) {
                IpGroup *q;
                if (ng >= IP_SRC_MAX) break;
                q = &sIpGroup[t][ng];
                memcpy(q->anc, p[i].anc, sizeof q->anc);
                q->cOk = ip_ndc(q->anc, q->c);
                q->c[2] = q->cOk ? (float)q->anc[2] / (float)q->anc[3] : 0.0f;
                q->pair = -1;
                q->start = q->count = q->fill = q->total = 0;
                *e = ++ng;
                g = ng - 1;
                break;
            }
            if (!memcmp(sIpGroup[t][*e - 1].anc, p[i].anc, sizeof p[i].anc)) {
                g = *e - 1;
                break;
            }
        }
        sIpGroupOf[t][i] = g;
        if (g >= 0) sIpGroup[t][g].total++;
    }
    sIpNg[t] = ng;
}

static int ip_cell_at(float x, float y) {
    int cx = (int)floorf(x / IP_CELL), cy = (int)floorf(y / IP_CELL);
    if (cx < -64 || cx > 63 || cy < -64 || cy > 63) return -1; /* far off the screen */
    return (cy + 64) * 128 + (cx + 64);
}

static int ip_cmp_cell(const void *x, const void *y) {
    int a = sIpGroup[0][*(const int *)x].cell, b = sIpGroup[0][*(const int *)y].cell;
    return a < b ? -1 : a > b;
}

static int ip_cmp_pair(const void *x, const void *y) {
    const IpPair *p = (const IpPair *)x, *q = (const IpPair *)y;
    if (p->d != q->d) return p->d < q->d ? -1 : 1;
    if (p->b != q->b) return p->b < q->b ? -1 : 1;
    return p->a < q->a ? -1 : p->a > q->a;
}

static void ip_pair_add(int *np, float d, int b, int a) {
    if (*np >= IP_PAIR_MAX) return;
    sIpPairs[*np].d = d;
    sIpPairs[*np].b = b;
    sIpPairs[*np].a = a;
    ++*np;
}

/* Pairs B's objects with A's (IpGroup.pair). An origin far off the screen or behind the eye pairs
 * only with an identical one, apart from large objects (below). */
static void ip_pair_groups(void) {
    IpGroup *ga = sIpGroup[0], *gb = sIpGroup[1];
    int na = sIpNg[0], nb = sIpNg[1], np = 0, nc = 0, i, j;
    if (!sIpPairs) sIpPairs = (IpPair *)malloc(sizeof(IpPair) * IP_PAIR_MAX);
    if (!sIpPairs) return;
    for (i = 0; i < na; i++) {
        ga[i].cell = ga[i].cOk ? ip_cell_at(ga[i].c[0], ga[i].c[1]) : -1;
        if (ga[i].cell >= 0) sIpCellOrd[nc++] = i;
    }
    qsort(sIpCellOrd, (size_t)nc, sizeof(int), ip_cmp_cell);
    /* Objects that did not move have identical origins. From here on the origin table holds A's
     * objects. */
    memset(sIpGH, 0, sizeof sIpGH);
    for (i = 0; i < na; i++) {
        u32 h = ip_anc_hash(ga[i].anc);
        while (sIpGH[h & (IP_HASH - 1)]) h++;
        sIpGH[h & (IP_HASH - 1)] = i + 1;
    }
    for (i = 0; i < nb; i++) {
        u32 h = ip_anc_hash(gb[i].anc);
        int cell, dx, dy;
        for (;; h++) {
            int e = sIpGH[h & (IP_HASH - 1)];
            if (!e) break;
            if (!memcmp(ga[e - 1].anc, gb[i].anc, sizeof gb[i].anc)) {
                ip_pair_add(&np, 0.0f, i, e - 1);
                break;
            }
        }
        if (!gb[i].cOk || ip_cell_at(gb[i].c[0], gb[i].c[1]) < 0) continue;
        for (dy = -1; dy <= 1; dy++) {
            for (dx = -1; dx <= 1; dx++) {
                int lo = 0, hi = nc;
                cell = ip_cell_at(gb[i].c[0] + dx * IP_CELL, gb[i].c[1] + dy * IP_CELL);
                if (cell < 0) continue;
                while (lo < hi) {
                    int mid = (lo + hi) / 2;
                    if (ga[sIpCellOrd[mid]].cell < cell) lo = mid + 1;
                    else hi = mid;
                }
                for (; lo < nc && ga[sIpCellOrd[lo]].cell == cell; lo++) {
                    const IpGroup *q = &ga[sIpCellOrd[lo]];
                    float ex = q->c[0] - gb[i].c[0], ey = q->c[1] - gb[i].c[1], ez = q->c[2] - gb[i].c[2];
                    float d2 = ex * ex + ey * ey;
                    if (d2 > IP_CELL * IP_CELL || d2 + ez * ez == 0.0f) continue; /* 0: added */
                    ip_pair_add(&np, d2 + ez * ez, i, sIpCellOrd[lo]);
                }
            }
        }
    }
    qsort(sIpPairs, (size_t)np, sizeof(IpPair), ip_cmp_pair);
    for (j = 0; j < np; j++) {
        IpPair *p = &sIpPairs[j];
        if (gb[p->b].pair >= 0 || ga[p->a].pair >= 0) continue;
        gb[p->b].pair = p->a;
        ga[p->a].pair = p->b;
    }
    /* Large objects left over: the world, when the camera has taken its origin far off the screen
     * or behind the eye. Each is paired with A's left-over large object nearest in size, if the
     * difference is at most an eighth. Their polygons still have to match one by one. */
    for (i = 0; i < nb; i++) {
        int best = -1, bestD = 0;
        if (gb[i].pair >= 0 || gb[i].total <= IP_GROUP_SMALL) continue;
        for (j = 0; j < na; j++) {
            int d = ga[j].total > gb[i].total ? ga[j].total - gb[i].total : gb[i].total - ga[j].total;
            if (ga[j].pair >= 0 || ga[j].total <= IP_GROUP_SMALL || d * 8 > gb[i].total) continue;
            if (best < 0 || d < bestD) best = j, bestD = d;
        }
        if (best < 0) continue;
        gb[i].pair = best;
        ga[best].pair = i;
    }
}

/* Whether a polygon is 2D: every vertex's w is the constant of the game's orthographic
 * projections. Menus draw panels and cursors this way. Normally not interpolated, or a cursor
 * would lag behind its row's text. */
#define IP_W_ONE 0x400000
static BOOL ip_flat_poly(const IpSrc *p) {
    int j;
    for (j = 0; j < p->n; j++)
        if (p->v[j].pos[3] != IP_W_ONE) return FALSE;
    return TRUE;
}

static int ip_cmp_float(const void *x, const void *y) {
    float a = *(const float *)x, b = *(const float *)y;
    return a < b ? -1 : a > b;
}

/* While the tv layer pans an event's view (HW_INTERP_EVENT_PAN) the whole world moves, and the
 * nearest polygon is often another one. Finds the median movement of the polygons that occur
 * once in each list, and shifts A's polygons and objects by it before comparing. */
static void ip_unpan(const IpSrc *a, const IpSrc *b, int na, int nb) {
    static float move[2][IP_SRC_MAX];
    int i, k, n = 0;
    for (i = 0; i < na; i++) sIpKey[i] = a[i].key1;
    ip_index(sIpKey, na);
    for (i = 0; i < nb; i++) {
        IpBucket *q = ip_find(b[i].key1, FALSE);
        if (q) q->seen++;
    }
    for (i = 0; i < nb; i++) {
        const IpBucket *q = ip_find(b[i].key1, FALSE);
        const float *was, *c = sIpC[1][i];
        if (!q || q->count != 1 || q->seen != 1 || ip_flat_poly(&b[i])) continue;
        was = sIpC[0][sIpOrd[q->start]];
        if (was[0] > 1e8f || fabsf(c[0]) > 1.0f || fabsf(c[1]) > 1.0f) continue;
        move[0][n] = c[0] - was[0];
        move[1][n++] = c[1] - was[1];
    }
    if (n < 8) return;
    for (k = 0; k < 2; k++) {
        float d;
        qsort(move[k], (size_t)n, sizeof(float), ip_cmp_float);
        d = move[k][n / 2];
        for (i = 0; i < na; i++)
            if (sIpC[0][i][0] < 1e8f) sIpC[0][i][k] += d;
        for (i = 0; i < sIpNg[0]; i++) sIpGroup[0][i].c[k] += d;
    }
}

/* How far B's polygon i moved from A's m: the mean over its vertices, in clip space */
static void ip_delta(const IpSrc *a, const IpSrc *b, int m, int i, s32 *d) {
    int j, k;
    for (k = 0; k < 4; k++) {
        s64 sum = 0;
        for (j = 0; j < b[i].n; j++) sum += (s64)b[i].v[j].pos[k] - a[m].v[j].pos[k];
        d[k] = (s32)(sum / b[i].n);
    }
}

/* Whether the whole list is 2D. It is then shown as it is. */
static BOOL ip_flat(const IpSrc *p, int n) {
    int i;
    for (i = 0; i < n; i++)
        if (!ip_flat_poly(&p[i])) return FALSE;
    return TRUE;
}

/* The polygon of A that B's i, part of a battle's HUD, stands in for: same shape, same place, other
 * contents, as in a list's rows when the cursor moves. By key1 it would slide in from another row.
 * -1 if there is none. */
static int ip_slot(const IpSrc *a, const IpSrc *b, int na, int i) {
    int g = sIpGroupOf[1][i], j, best = -1;
    if (g < 0 || sIpGroup[1][g].pair < 0 || b[i].anc[2] != 0 || !ip_flat_poly(&b[i])) return -1;
    for (j = 0; j < na; j++) {
        if (a[j].key2 != b[i].key2 || sIpUsed[j] || sIpGroupOf[0][j] != sIpGroup[1][g].pair) continue;
        if (ip_dist(sIpC[0][j], sIpC[1][i]) > 0.001f) continue;
        if (a[j].key1 == b[i].key1) return j;
        if (best < 0) best = j;
    }
    return best;
}

/* Matches B's polygons to A's. match[i] is the index in A, IP_MOVED (A had it at B's place less
 * delta[i]) or -1 (drawn where it is). FALSE when the list is not to be interpolated. */
static BOOL ip_match(IpSlot *s) {
    const IpSrc *a = s->src[s->cur ^ 1], *b = s->src[s->cur];
    int na = s->n[s->cur ^ 1], nb = s->n[s->cur], i, matched = 0, moved = 0, far = 0, flat = 0, at;
    int event = (s->tv[s->cur] & HW_TV_DUAL) ? hw_interp_event : 0;
    BOOL over = event && (s->tv[s->cur] & HW_TV_LAYER1); /* an event's 2D over its hidden world */
    BOOL cut;
    if (!s->match) s->match = (int *)malloc(sizeof(int) * IP_SRC_MAX);
    if (!s->delta) s->delta = (s32(*)[4])malloc(sizeof(s32) * 4 * IP_SRC_MAX);
    if (!s->match || !s->delta || na == 0 || nb == 0) return FALSE;
    for (i = 0; i < na; i++) ip_centre(&a[i], sIpC[0][i]);
    for (i = 0; i < nb; i++) {
        ip_centre(&b[i], sIpC[1][i]);
        s->match[i] = -1;
    }
    memset(sIpUsed, 0, (size_t)na);
    ip_groups(0, a, na);
    ip_groups(1, b, nb);
    if ((event & HW_INTERP_EVENT_PAN) && !over) ip_unpan(a, b, na, nb);
    ip_pair_groups();
    /* First the polygons with the same key1 in the paired object. */
    for (i = 0; i < na; i++) sIpKey[i] = ip_mix(a[i].key1, (u32)sIpGroupOf[0][i] * 0x9E3779B1u + 1u);
    ip_index(sIpKey, na);
    for (i = 0; i < nb && hw_interp_flat; i++) {
        int m = ip_slot(a, b, na, i);
        IpBucket *k;
        if (m < 0) continue;
        s->match[i] = m;
        sIpUsed[m] = 1;
        matched++;
        sIpGroup[1][sIpGroupOf[1][i]].count++;
        k = ip_find(ip_mix(b[i].key1, (u32)sIpGroupOf[0][m] * 0x9E3779B1u + 1u), FALSE);
        if (k) k->seen++;
    }
    for (i = 0; i < nb; i++) {
        int g = sIpGroupOf[1][i], m;
        if (g < 0 || sIpGroup[1][g].pair < 0 || s->match[i] >= 0) continue;
        m = ip_pick(ip_mix(b[i].key1, (u32)sIpGroup[1][g].pair * 0x9E3779B1u + 1u), i, (float)IP_MOVE_MAX);
        if (m < 0) continue;
        s->match[i] = m;
        sIpUsed[m] = 1;
        matched++;
        sIpGroup[1][g].count++;
        if (ip_dist(sIpC[0][m], sIpC[1][i]) > IP_CUT_MOVE) far++;
    }
    /* The rest of each paired object, such as a cell whose picture changed. A small object moves
     * as its origin did, completely if under half of it matched: when a character turns, the
     * same picture can be another part of the body. In a large one (the world) a polygon follows
     * the nearest matched polygon. Unpaired objects are drawn where they are. */
    for (i = at = 0; i < sIpNg[1]; i++) {
        sIpGroup[1][i].start = at;
        at += sIpGroup[1][i].count;
    }
    for (i = 0; i < nb; i++) {
        IpGroup *g;
        if (sIpGroupOf[1][i] < 0 || s->match[i] < 0) continue;
        g = &sIpGroup[1][sIpGroupOf[1][i]];
        sIpGM[g->start + g->fill++] = i;
    }
    for (i = 0; i < nb; i++) {
        IpGroup *g;
        BOOL small;
        int k;
        if (sIpGroupOf[1][i] < 0) continue;
        g = &sIpGroup[1][sIpGroupOf[1][i]];
        if (g->pair < 0) continue;
        small = g->total <= IP_GROUP_SMALL;
        if (s->match[i] >= 0 && !(small && g->count * 2 < g->total)) continue;
        if (!small && g->count > 0) {
            /* of the matched polygons around i in list order, the nearest on the screen */
            int lo = 0, hi = g->count, j, best = -1;
            float bestD = 1e30f;
            while (lo < hi) {
                int mid = (lo + hi) / 2;
                if (sIpGM[g->start + mid] < i) lo = mid + 1;
                else hi = mid;
            }
            for (j = lo - 16 < 0 ? 0 : lo - 16; j < g->count && j < lo + 16; j++) {
                int q = sIpGM[g->start + j];
                float d = ip_dist(sIpC[1][q], sIpC[1][i]);
                if (d < bestD) {
                    bestD = d;
                    best = q;
                }
            }
            ip_delta(a, b, s->match[best], best, s->delta[i]);
        } else {
            const IpGroup *q = &sIpGroup[0][g->pair];
            for (k = 0; k < 4; k++) s->delta[i][k] = g->anc[k] - q->anc[k];
        }
        s->match[i] = IP_MOVED;
        moved++;
    }
    /* 2D polygons are drawn where they are and left out of the counts below, except in battles and
     * dual-screen events (hw_interp_flat, hw_interp_event). In the layer over an event's world, the
     * hidden world is left out instead. */
    for (i = 0; i < nb && (over || (!hw_interp_flat && !event)); i++) {
        if (ip_flat_poly(&b[i]) == over) continue;
        if (s->match[i] >= 0) {
            matched--;
            if (ip_dist(sIpC[0][s->match[i]], sIpC[1][i]) > IP_CUT_MOVE) far--;
        }
        s->match[i] = -1;
        flat++;
    }
    /* Not interpolated: a list that shares few polygons with the one before (another scene, or
     * the two DS screens' 3D on alternate frames), or most of whose polygons moved far (a camera
     * cut). */
    cut = matched * 4 < nb - flat || (matched >= 8 && far * 2 > matched);
    {
        /* RH_IPLOG=N: every N lists, prints how many polygons were matched, moved and cut */
        static int every = -1, cnt;
        static long sumB, sumM, sumMoved, sumFar, cuts, sumFlat;
        if (every < 0) every = getenv("RH_IPLOG") ? atoi(getenv("RH_IPLOG")) : 0;
        if (every > 0) {
            sumB += nb;
            sumM += matched;
            sumMoved += moved;
            sumFar += far;
            sumFlat += flat;
            cuts += cut;
            if (++cnt >= every) {
                fprintf(stderr, "interp frame %ld: %ld lists, polygons %ld, matched %ld (%.1f%%), moved %ld, 2D %ld, far %ld, cuts %ld\n",
                        g_gpu3dVblanks, (long)cnt, sumB, sumM, sumB ? 100.0 * sumM / sumB : 0.0, sumMoved, sumFlat, sumFar, cuts);
                cnt = 0;
                sumB = sumM = sumMoved = sumFar = cuts = sumFlat = 0;
            }
        }
    }
    return !cut;
}

/* With RH_IPLOG, prints a layer's kind (2D or 3D) whenever it changes. */
static void ip_log_kind(int slot, BOOL flat, int n) {
    static int on = -1, last[2] = { -1, -1 };
    if (on < 0) on = getenv("RH_IPLOG") != NULL;
    if (!on || last[slot] == (int)flat) return;
    last[slot] = (int)flat;
    fprintf(stderr, "interp frame %ld: layer %d %s (%d polygons)\n", g_gpu3dVblanks, slot,
            flat ? "2D alone, not interpolated" : "3D", n);
}

/* Makes the list the latest one of `slot`. */
static void ip_take(const PolyList *pl, int slot, u32 param, BOOL keepColor) {
    IpSlot *s = &sIp[slot];
    int c = s->cur ^ 1;
    BOOL flat;
    if (!s->src[c]) s->src[c] = (IpSrc *)malloc(sizeof(IpSrc) * IP_SRC_MAX);
    if (!s->src[c] || !pl->ip || !pl->ipAll) {
        s->have = 0;
        return;
    }
    memcpy(s->src[c], pl->ip, sizeof(IpSrc) * (size_t)pl->nip);
    s->n[c] = pl->nip;
    s->vb[c] = g_gpu3dVblanks;
    s->tv[c] = pl->tv;
    /* For a DS screen's list, also which screen it is on (POWCNT1's display swap): when the game
     * draws 3D on both screens they alternate each frame, and their lists must not be matched with
     * each other. */
    if (!pl->tv) s->tv[c] |= (gpu2d_read32(0x04000304u) & 0x8000u) << 16;
    s->cur = c;
    s->swapParam = param;
    s->keepColor = keepColor;
    if (s->have < 2) s->have++;
    flat = ip_flat(s->src[c], s->n[c]);
    ip_log_kind(slot, flat, s->n[c]);
    s->flat = flat;
    s->lerp = s->have == 2 && !flat && s->tv[0] == s->tv[1] && s->vb[c] - s->vb[c ^ 1] <= IP_SPAN_MAX && ip_match(s);
}

/* Keeps the frame just handed to the backend, for the frames in between. */
static void ip_frame(const HwAccel3d *f, const PolyList *pl, BOOL dual) {
    int i;
    if (!hw_interp) {
        ip_reset();
        return;
    }
    if (dual) {
        int layer = (pl->tv & HW_TV_LAYER1) ? 1 : 0;
        if (!sIpF.dual) sIp[layer ^ 1].have = 0;
        ip_take(pl, layer, sDualParam[layer], layer == 1 && sDualHave[0]);
        sIpF.f = *f;
        sIpF.f.nlist = 0;
        for (i = 0; i < 2; i++) {
            if (!sDualHave[i]) continue;
            sIpF.slot[sIpF.f.nlist] = i;
            sIpF.f.list[sIpF.f.nlist].swapParam = sDualParam[i];
            sIpF.f.list[sIpF.f.nlist].keepColor = i == 1 && sDualHave[0];
            sIpF.f.nlist++;
        }
    } else {
        if (sIpF.dual) sIp[0].have = 0;
        sIp[1].have = 0;
        ip_take(pl, 0, f->list[0].swapParam, FALSE);
        sIpF.f = *f;
        sIpF.slot[0] = 0;
    }
    memcpy(sIpF.rregs, f->rregs, sizeof sIpF.rregs);
    sIpF.f.rregs = sIpF.rregs;
    sIpF.dual = dual;
    sIpF.ok = TRUE;
    for (i = 0; i < sIpF.f.nlist; i++)
        if (sIp[sIpF.slot[i]].have == 0) sIpF.ok = FALSE;
    {
        /* RH_IPLOG: prints when frames start or stop being interpolated.
         * port/tests/check_framerate.py reads these lines. */
        static int on = -1, last = -1;
        int lerp = 0;
        if (on < 0) on = getenv("RH_IPLOG") != NULL;
        if (on) {
            for (i = 0; sIpF.ok && i < sIpF.f.nlist; i++) lerp |= sIp[sIpF.slot[i]].lerp != 0;
            if (lerp != last) fprintf(stderr, "interp frame %ld: frames %s\n", g_gpu3dVblanks, lerp ? "interpolated" : "as they are");
            last = lerp;
        }
    }
}

/* Finds where point c of polygon v was when the polygon was at pv. c is written as a weighted sum
 * of three of v's vertices, from x, y and w, and the same sum is taken of pv's. Polygons are flat,
 * so three vertices are enough. FALSE when no three of them give a usable sum. */
static BOOL ip_prev_point(const CVtx *v, const CVtx *pv, int n, const CVtx *c, CVtx *out) {
    static const int kAx[3] = { 0, 1, 3 };
    int tri, i, k;
    for (tri = 0; tri + 2 < n; tri++) {
        const CVtx *a[3], *p[3];
        double m[3][3], r[3], det, b[3], scale = 0.0;
        a[0] = &v[0], a[1] = &v[tri + 1], a[2] = &v[tri + 2];
        p[0] = &pv[0], p[1] = &pv[tri + 1], p[2] = &pv[tri + 2];
        for (i = 0; i < 3; i++) {
            for (k = 0; k < 3; k++) {
                m[i][k] = (double)a[k]->pos[kAx[i]];
                if (fabs(m[i][k]) > scale) scale = fabs(m[i][k]);
            }
            r[i] = (double)c->pos[kAx[i]];
        }
        det = m[0][0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
              m[0][2] * (m[1][0] * m[2][1] - m[1][1] * m[2][0]);
        if (fabs(det) < scale * scale * scale * 1e-9 || det == 0.0) continue;
        b[0] = (r[0] * (m[1][1] * m[2][2] - m[1][2] * m[2][1]) - m[0][1] * (r[1] * m[2][2] - m[1][2] * r[2]) +
                m[0][2] * (r[1] * m[2][1] - m[1][1] * r[2])) / det;
        b[1] = (m[0][0] * (r[1] * m[2][2] - m[1][2] * r[2]) - r[0] * (m[1][0] * m[2][2] - m[1][2] * m[2][0]) +
                m[0][2] * (m[1][0] * r[2] - r[1] * m[2][0])) / det;
        b[2] = (m[0][0] * (m[1][1] * r[2] - r[1] * m[2][1]) - m[0][1] * (m[1][0] * r[2] - r[1] * m[2][0]) +
                r[0] * (m[1][0] * m[2][1] - m[1][1] * m[2][0])) / det;
        cv_copy(out, c);
        for (k = 0; k < 4; k++) {
            double x = b[0] * p[0]->pos[k] + b[1] * p[1]->pos[k] + b[2] * p[2]->pos[k];
            if (!(fabs(x) < 2e9)) return FALSE;
            out->pos[k] = (s32)floor(x + 0.5);
        }
        return TRUE;
    }
    return FALSE;
}

/* emit_polygon for a frame in between: adds polygon s at vertices v to pl. pv (hw_motion) holds its
 * vertices' places in the previous picture, NULL if they are to count as unmoved. */
static void ip_emit(PolyList *pl, const IpSrc *s, const CVtx *v, const CVtx *pv) {
    CVtx buf[CLIP_BUF];
    SVtx *sv;
    Poly *pp;
    double area = 0.0;
    BOOL front, clipped = FALSE;
    int i, n = s->n, cnt, ocAnd = 0x3F, ocOr = 0, xmin, xmax, ymin, ymax;
    s32 wmin;
    if (pl->npoly >= POLY_MAX) return;
    for (i = 1; i + 1 < n; i++) area += facing(&v[0], &v[i], &v[i + 1]);
    if (area > 0.0) {
        if (!(s->attr & PA_FRONT)) return;
        front = TRUE;
    } else if (area < 0.0) {
        if (!(s->attr & PA_BACK)) return;
        front = FALSE;
    } else {
        front = TRUE;
    }
    for (i = 0; i < n; i++) {
        int oc = outcode(&v[i]);
        ocAnd &= oc;
        ocOr |= oc;
    }
    if (ocAnd) return;
    if ((ocOr & 32) && !(s->attr & PA_FAR_CLIP)) return;
    for (i = 0; i < n; i++) cv_copy(&buf[i], &v[i]);
    cnt = n;
    if (ocOr) {
        s64 vpW, vpH; /* as emit_polygon, or frames in between would be cut differently */
        BOOL guard = side_guard_ok(s->vpTv, s->vp[0], s->vp[1], s->vp[2], s->vp[3], ocOr);
        if (guard) {
            side_guard_full(s->vpTv, s->vp[0], s->vp[1], s->vp[2], s->vp[3], &vpW, &vpH);
            for (i = 0; i < n; i++) {
                if (!side_guard_vtx(&buf[i], vpW, vpH)) { guard = FALSE; break; }
            }
        }
        if (!guard) {
            cnt = clip_polygon(buf, n, ocOr);
            if (cnt < 3) return;
            if (cnt > POLY_VTX_MAX) cnt = POLY_VTX_MAX;
            clipped = TRUE;
        }
    }
    if (pl->nvtx + cnt > GPU3D_VTX_MAX) return;
    sv = &pl->vtx[pl->nvtx];
    xmin = ymin = 0x7FFFFFFF;
    xmax = ymax = -0x7FFFFFFF;
    wmin = 0x7FFFFFFF;
    for (i = 0; i < cnt; i++) {
        project_vp(&buf[i], &sv[i], pl->sub[pl->nvtx + i], s->vpTv, s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
        if (sIpPrevOut) {
            float *o = sIpPrevOut[pl->nvtx + i];
            CVtx pc;
            SVtx ps;
            o[0] = pl->sub[pl->nvtx + i][0];
            o[1] = pl->sub[pl->nvtx + i][1];
            if (pv) {
                BOOL ok = TRUE;
                if (clipped) ok = ip_prev_point(v, pv, n, &buf[i], &pc);
                else cv_copy(&pc, &pv[i]);
                if (ok && pc.pos[3] > 0) {
                    float q[2];
                    project_vp(&pc, &ps, q, s->vpTv, s->vp[0], s->vp[1], s->vp[2], s->vp[3]);
                    /* a place far off the frame was not visible */
                    if (fabsf(q[0] - o[0]) < 4096.0f && fabsf(q[1] - o[1]) < 4096.0f) o[0] = q[0], o[1] = q[1];
                }
            }
        }
        if (sv[i].x < xmin) xmin = sv[i].x;
        if (sv[i].x > xmax) xmax = sv[i].x;
        if (sv[i].y < ymin) ymin = sv[i].y;
        if (sv[i].y > ymax) ymax = sv[i].y;
        if (sv[i].w < wmin) wmin = sv[i].w;
    }
    if (xmin == xmax && ymin == ymax && !(s->attr & PA_1DOT) && wmin > (s32)((s->dot1 & 0x7FFF) << 9)) return;
    pp = &pl->poly[pl->npoly++];
    pp->attr = s->attr;
    pp->tex = s->tex;
    pp->pltt = s->pltt;
    pp->v0 = pl->nvtx;
    pp->nv = (u8)cnt;
    pp->front = (u8)front;
    pp->tvVp = s->tvVp;
    if (ocOr && !clipped) side_guard_extent(s->vpTv, &ymin, &ymax);
    pp->ymin = (s16)(ymin < -1000 ? -1000 : ymin);
    pp->ymax = (s16)(ymax > 1000 ? 1000 : ymax);
    pl->nvtx += cnt;
}

/* Places polygon q of B at t of the way from A to B. In A it was p, or with p NULL, q moved back by
 * d. */
static void ip_place(CVtx *v, const IpSrc *q, const IpSrc *p, const s32 *d, double t) {
    int j, k;
    for (j = 0; j < q->n; j++) {
        cv_copy(&v[j], &q->v[j]);
        for (k = 0; k < 4; k++) {
            double x = p ? (double)p->v[j].pos[k] + ((double)q->v[j].pos[k] - (double)p->v[j].pos[k]) * t
                         : (double)q->v[j].pos[k] - (double)d[k] * (1.0 - t);
            if (x > 2e9) x = 2e9;
            if (x < -2e9) x = -2e9;
            v[j].pos[k] = (s32)floor(x + 0.5);
        }
    }
}

/* Builds slot s's latest list with its polygons alpha of the way from the previous list's
 * positions. prev (hw_motion) receives each vertex's place in the previous picture, where the
 * polygons were beta of the way. A negative beta extrapolates to before the earlier list. */
static void ip_build(PolyList *pl, const IpSlot *s, double alpha, float (*prev)[2], BOOL motion, double beta) {
    const IpSrc *a = s->src[s->cur ^ 1], *b = s->src[s->cur];
    int i, nb = s->n[s->cur];
    reset_list(pl);
    pl->tv = s->tv[s->cur];
    sIpPrevOut = prev;
    for (i = 0; i < nb; i++) {
        const IpSrc *q = &b[i];
        int m = s->lerp ? s->match[i] : -1;
        CVtx v[4], pv[4];
        BOOL was = prev && motion && m != -1;
        if (was) ip_place(pv, q, m >= 0 ? &a[m] : NULL, s->delta[i], beta);
        if (m != -1 && alpha < 1.0) {
            ip_place(v, q, m >= 0 ? &a[m] : NULL, s->delta[i], alpha);
            ip_emit(pl, q, v, was ? pv : NULL);
        } else {
            ip_emit(pl, q, q->v, was ? pv : NULL);
        }
    }
    fit_viewport(pl);
    sIpPrevOut = NULL;
}

static void ip_off(void) {
    if (sIpF.shown && hw_accel && hw_accel->render3d_ip) hw_accel->render3d_ip(hw_accel->user, NULL);
    sIpF.shown = FALSE;
}

void gpu3d_interp_present(double frac) {
    double t = (double)g_gpu3dVblanks + frac, alpha[2] = { 1.0, 1.0 };
    HwAccel3d f;
    BOOL any = FALSE;
    int i;
    if (!hw_accel || !hw_accel->render3d_ip) return;
    if (!hw_interp || !sIpF.ok) {
        ip_off();
        return;
    }
    for (i = 0; i < sIpF.f.nlist; i++) {
        const IpSlot *s = &sIp[sIpF.slot[i]];
        long span = s->vb[s->cur] - s->vb[s->cur ^ 1];
        if (s->lerp && span > 0 && span <= IP_SPAN_MAX) {
            alpha[i] = (t - (double)s->vb[s->cur]) / (double)span;
            if (alpha[i] < 0.0) alpha[i] = 0.0;
        }
        if (hw_motion & 2) alpha[i] = 1.0;
        if (alpha[i] < 1.0) any = TRUE;
        else alpha[i] = 1.0;
        if ((hw_motion & 1) && !s->flat) any = TRUE; /* every picture with 3D carries its motion */
    }
    if (!any) {
        sIpShown[0].ok = sIpShown[1].ok = FALSE;
        ip_off();
        return;
    }
    if (sIpF.shown && sIpF.drawnSerial == sIpF.f.serial && sIpF.alpha[0] == alpha[0] && sIpF.alpha[1] == alpha[1])
        return; /* drawn already */
    f = sIpF.f;
    for (i = 0; i < f.nlist; i++) {
        PolyList *pl = &sIpList[i];
        const IpSlot *sl = &sIp[sIpF.slot[i]];
        int si = sIpF.slot[i];
        BOOL motion = FALSE;
        double beta = 0.0;
        if ((hw_motion & 1) && sIpShown[si].ok && sl->lerp) {
            /* the previous picture was of this list, or of the one before it */
            if (sIpShown[si].vb == sl->vb[sl->cur]) motion = TRUE, beta = sIpShown[si].alpha;
            else if (sIpShown[si].vb == sl->vb[sl->cur ^ 1]) motion = TRUE, beta = sIpShown[si].alpha - 1.0;
            if (beta < -1.0) beta = -1.0;
        }
        ip_build(pl, sl, alpha[i], (hw_motion & 1) ? sIpPrev[i] : NULL, motion, beta);
        accel_list(&f.list[i], pl, sIpF.f.list[i].swapParam, sIpF.f.list[i].keepColor);
        if (hw_motion & 1) {
            f.list[i].prev = &sIpPrev[i][0][0];
            f.list[i].cut = !motion && !sl->flat;
            sIpShown[si].ok = TRUE;
            sIpShown[si].vb = sl->vb[sl->cur];
            sIpShown[si].alpha = alpha[i];
        }
    }
    hw_accel->render3d_ip(hw_accel->user, &f);
    sIpF.shown = TRUE;
    sIpF.drawnSerial = f.serial;
    sIpF.alpha[0] = alpha[0];
    sIpF.alpha[1] = alpha[1];
}

static void ip_reset(void) {
    sIp[0].have = sIp[1].have = 0;
    sIpShown[0].ok = sIpShown[1].ok = FALSE;
    sIpF.ok = FALSE;
    sIpF.dual = FALSE;
}
#endif

#ifdef HW_GPU_EXTERNAL
static void ext_list(Hw3dList *o, const PolyList *pl, u32 param) {
    o->poly = pl->poly;
    o->vtx = pl->vtx;
    o->spare = NULL;
    o->npoly = pl->npoly;
    o->nvtx = pl->nvtx;
    o->tv = pl->tv;
    o->swapParam = param;
    o->slot = 0;
    o->kept = FALSE;
    o->wmin = pl->wmin < 1.0f ? 1.0f : pl->wmin;
    o->wmax = pl->wmax < 1.0f ? 1.0f : pl->wmax;
    o->ncls = pl->ncls;
    memcpy(o->depA, pl->depA, sizeof o->depA);
    memcpy(o->depB, pl->depB, sizeof o->depB);
}

/* Hands the list to the backend (hw.h). For dual 3D the other layer's list is the copy the backend
 * kept. */
static void ext_render(PolyList *pl, u32 param) {
    Hw3dFrame f;
    Hw3dList *mine;
    f.nlist = 0;
    f.disp3dcnt = gx.disp3dcnt;
    f.rregs = gx.rregs;
    f.scale = hw_tv_scale;
    if (pl->tv & HW_TV_DUAL) {
        int layer = (pl->tv & HW_TV_LAYER1) ? 1 : 0, i;
        sDualParam[layer] = param;
        sDualHave[layer] = TRUE;
        for (i = 0; i < 2; i++) {
            Hw3dList *o;
            if (!sDualHave[i]) continue;
            o = &f.list[f.nlist++];
            if (i == layer) {
                ext_list(o, pl, param);
                mine = o;
            } else {
                memset(o, 0, sizeof *o);
                o->tv = pl->tv;
                o->swapParam = sDualParam[i];
                o->kept = TRUE;
            }
            o->slot = i;
        }
    } else {
        sDualHave[0] = sDualHave[1] = FALSE;
        mine = &f.list[f.nlist++];
        ext_list(mine, pl, param);
    }
    sOutTv = pl->tv;
    hw_ext_render3d(&f);
    /* The backend kept the vertex array and gave another for the next list. This list is not read
     * again: a snapshot saves it empty. */
    if (mine->spare) pl->vtx = mine->spare;
}
#endif

void gpu3d_render(void) {
    if (sRenderPending) {
        PolyList *rl = render_src();
        sRenderPending = FALSE;
        sScale = rl->tv ? hw_tv_scale : 1;
        sW = rl->tv ? HW_TV_FRAME_W(rl->tv) * sScale : SCR_W;
        sOrgX = HW_TV_ORIGIN_X + HW_TV_SIDE(rl->tv);
        sH = rl->tv ? HW_TV_H * sScale : SCR_H;
        fit_viewport(rl); /* only changes a list loaded from a state */
#ifdef HW_GPU_EXTERNAL
        ext_render(rl, sRenderParam);
        if (hw_ext_render3d_again()) sRenderPending = TRUE;
#else
        if (hw_accel) {
            accel_render(rl, sRenderParam);
            return;
        }
        if (rl->tv & HW_TV_DUAL) {
            render_dual(rl, sRenderParam);
            return;
        }
        sDualHave[0] = sDualHave[1] = FALSE;
        render_list(rl, sRenderParam);
#endif
    }
}

/* ---- tv layout ---- */

void gpu3d_tv_set_screen(u32 bits) {
    gx.tvScreen = (bits & HW_TV_ON) ? bits : 0;
}

void gpu3d_tv_set_viewport(int x1, int y1, int x2, int y2) {
    gx.tvX1 = x1 < 0 ? 0 : x1 > HW_TV_WMAX - 1 ? HW_TV_WMAX - 1 : x1;
    gx.tvX2 = x2 < gx.tvX1 ? gx.tvX1 : x2 > HW_TV_WMAX - 1 ? HW_TV_WMAX - 1 : x2;
    gx.tvY1 = y1 < 0 ? 0 : y1 > HW_TV_H - 1 ? HW_TV_H - 1 : y1;
    gx.tvY2 = y2 < gx.tvY1 ? gx.tvY1 : y2 > HW_TV_H - 1 ? HW_TV_H - 1 : y2;
    if (!gx.tvVp && sLists[gx.build]->npoly) sVpMixed = TRUE;
    gx.tvVp = TRUE;
    VP_DIRTY();
}

u32 gpu3d_tv_shown(void) {
    return sOutTv;
}

void gpu3d_get_tv_line(int y, u16 *color, u8 *alpha) {
    int fw = HW_TV_FRAME_W(sOutTv), s = hw_tv_scale, w = fw * s, x, k, row;
    memset(color, 0, (size_t)w * sizeof(u16));
    memset(alpha, 0, (size_t)w);
#ifdef HW_GPU_EXTERNAL
    return;
#else
    if (sOutStale) out_fresh();
#endif
    if (y < 0 || y >= HW_TV_H * s) return;
    if (sOutW != SCR_W) {
        /* a tv frame, possibly at another scale if it is from a loaded state */
        k = sOutW / fw;
        if (k == s) {
            memcpy(color, &sOutColor[y * w], (size_t)w * sizeof(u16));
            memcpy(alpha, &sOutAlpha[y * w], (size_t)w);
            return;
        }
        row = y * k / s * sOutW;
        for (x = 0; x < w; x++) {
            color[x] = sOutColor[row + x * k / s];
            alpha[x] = sOutAlpha[row + x * k / s];
        }
        return;
    }
    y = y / s - HW_TV_ORIGIN_Y;
    if (y < 0 || y >= SCR_H) return;
    for (x = 0; x < SCR_W * s; x++) {
        color[HW_TV_ORIGIN_X * s + x] = sOutColor[y * SCR_W + x / s];
        alpha[HW_TV_ORIGIN_X * s + x] = sOutAlpha[y * SCR_W + x / s];
    }
}

/* The DS screen's line. Of a tv frame it is the middle 256x192, one pixel of each scaled one. */
void gpu3d_get_line(int y, u16 *color, u8 *alpha) {
    int row, k, x;
#ifdef HW_GPU_EXTERNAL
    y = -1;
#else
    if (sOutStale) out_fresh();
#endif
    if (y < 0 || y >= SCR_H) {
        memset(color, 0, SCR_W * sizeof(u16));
        memset(alpha, 0, SCR_W);
        return;
    }
    if (sOutW == SCR_W) {
        memcpy(color, &sOutColor[y * SCR_W], SCR_W * sizeof(u16));
        memcpy(alpha, &sOutAlpha[y * SCR_W], SCR_W);
        return;
    }
    k = sOutW / HW_TV_FRAME_W(sOutTv);
    row = (y + HW_TV_ORIGIN_Y) * k * sOutW + (HW_TV_ORIGIN_X + HW_TV_SIDE(sOutTv)) * k;
    for (x = 0; x < SCR_W; x++) {
        color[x] = sOutColor[row + x * k];
        alpha[x] = sOutAlpha[row + x * k];
    }
}

/* Saves or loads a polygon list. Only the used entries go into a snapshot. */
static void list_state(HwState *s, PolyList *l) {
#ifdef HW_GPU_EXTERNAL
    /* Lists are in the renderer's form here (hw.h), so a snapshot gets them empty, in the PC's
     * format. Those of a PC snapshot are skipped, which loses the 3D of the frame being built when
     * it was made. */
    int npoly = 0, nvtx = 0, vram = 0;
    u32 tv = l->tv;
    HW_STATE_VAL(s, npoly);
    HW_STATE_VAL(s, nvtx);
    HW_STATE_VAL(s, vram);
    HW_STATE_VAL(s, tv);
    if (!s->loading) return;
    if (npoly < 0 || npoly > POLY_MAX || nvtx < 0 || nvtx > POLY_MAX * POLY_VTX_MAX) {
        hw_state_fail(s, "bad polygon list in snapshot");
        return;
    }
    hw_state_pad(s, (size_t)npoly * HW_POLY_STATE_SIZE + (size_t)nvtx * HW_VTX_STATE_SIZE);
    reset_list(l);
    l->tv = tv;
#else
    HW_STATE_VAL(s, l->npoly);
    HW_STATE_VAL(s, l->nvtx);
    HW_STATE_VAL(s, l->vram);
    HW_STATE_VAL(s, l->tv);
    if (s->loading) l->subOk = FALSE; /* not in a snapshot */
    if (l->npoly < 0 || l->npoly > POLY_MAX || l->nvtx < 0 || l->nvtx > GPU3D_VTX_MAX) {
        hw_state_fail(s, "bad polygon list in snapshot");
        l->npoly = l->nvtx = 0;
        return;
    }
    hw_state_bytes(s, l->poly, sizeof(Poly) * (size_t)l->npoly);
    hw_state_bytes(s, l->vtx, sizeof(SVtx) * (size_t)l->nvtx);
#endif
}

#ifdef RT_NATIVE_CHECK
/* For port/rt/native_check.c: saves (load FALSE) or restores the geometry engine's state around the
 * two runs of a checked call, in a buffer of gpu3d_check_size() bytes. The polygon lists are not
 * included, because only one of the two runs makes polygons. */
size_t gpu3d_check_size(void) {
    return sizeof gx
#ifndef HW_GPU_EXTERNAL
        + sizeof gp + sizeof sIpAnchor
#endif
        ;
}
void gpu3d_check_state(void *buf, BOOL load) {
    u8 *b = (u8 *)buf;
    if (!load) {
        memcpy(b, &gx, sizeof gx);
#ifndef HW_GPU_EXTERNAL
        memcpy(b + sizeof gx, &gp, sizeof gp);
        memcpy(b + sizeof gx + sizeof gp, sIpAnchor, sizeof sIpAnchor);
#endif
        return;
    }
    memcpy(&gx, b, sizeof gx);
#ifndef HW_GPU_EXTERNAL
    memcpy(&gp, b + sizeof gx, sizeof gp);
    memcpy(sIpAnchor, b + sizeof gx + sizeof gp, sizeof sIpAnchor);
#else
    sClipFOk = FALSE;
    sTexFOk = FALSE;
    prim_from_state();
#endif
    VP_DIRTY();
}
#endif

/* Saves or loads the geometry engine, the list being built, the one waiting to render and the last
 * rendered frame. The render target and the state latched per render are scratch. */
void gpu3d_state(HwState *s) {
    sVpMixed = TRUE;
    int i;
#ifndef HW_GPU_EXTERNAL
    if (!s->loading) out_fresh(); /* read back from a hardware renderer */
#endif
    hw_state_section(s, "gpu3d");
    HW_STATE_VAL(s, gx);
#ifndef HW_GPU_EXTERNAL
    if (s->loading) {
        gp.ok = FALSE;
        ip_reset();
    }
#endif
#ifdef HW_GPU_EXTERNAL
    sClipFOk = FALSE;
    sTexFOk = FALSE;
    if (s->loading) {
        prim_from_state();
        sTcF[0] = (float)gx.texCur[0];
        sTcF[1] = (float)gx.texCur[1];
    }
#endif
    VP_DIRTY();
    for (i = 0; i < 2; i++) list_state(s, sLists[i]);
    render_list_own(); /* a load overwrites it next */
    list_state(s, sRenderList);
    HW_STATE_VAL(s, sRenderParam);
    HW_STATE_VAL(s, sRenderPending);
    /* The frame is saved at 320x240 at most, so that a state loads at any hw_tv_scale: one pixel of
     * each tv pixel for a scaled frame, the middle 320 columns of a wide one. An external renderer
     * has no frame here. */
#ifdef HW_GPU_EXTERNAL
    if (0) {
#else
    if (!s->loading && sOutW > HW_TV_W) {
#endif
        static u16 color[TV_PIXELS];
        static u8 alpha[TV_PIXELS];
        int k = sOutW / HW_TV_FRAME_W(sOutTv), x0 = HW_TV_SIDE(sOutTv) * k, w = HW_TV_W, h = HW_TV_H, x, y;
        for (y = 0; y < HW_TV_H; y++) {
            for (x = 0; x < HW_TV_W; x++) {
                color[y * HW_TV_W + x] = sOutColor[y * k * sOutW + x0 + x * k];
                alpha[y * HW_TV_W + x] = sOutAlpha[y * k * sOutW + x0 + x * k];
            }
        }
        HW_STATE_VAL(s, color);
        HW_STATE_VAL(s, alpha);
        HW_STATE_VAL(s, w);
        HW_STATE_VAL(s, h);
    } else {
#ifdef HW_GPU_EXTERNAL
        hw_state_pad(s, TV_PIXELS * (sizeof(u16) + 1)); /* the PC's format */
#else
        hw_state_bytes(s, sOutColor, TV_PIXELS * sizeof(u16));
        hw_state_bytes(s, sOutAlpha, TV_PIXELS);
#endif
        HW_STATE_VAL(s, sOutW);
        HW_STATE_VAL(s, sOutH);
    }
#ifdef HW_GPU_EXTERNAL
    HW_STATE_VAL(s, sOutTv);
#else
    {
        /* a wide frame is saved as its middle 320 columns, so without its side bits */
        u32 tv = s->loading ? 0 : sOutTv & 0x00FFFFFFu;
        HW_STATE_VAL(s, tv);
        if (s->loading) sOutTv = tv;
    }
#endif
    {
        s64 vb = g_gpu3dVblanks;
        HW_STATE_VAL(s, vb);
        g_gpu3dVblanks = (long)vb;
    }
#ifndef HW_GPU_EXTERNAL
    if (s->loading) out_hand_over();
#endif
}
