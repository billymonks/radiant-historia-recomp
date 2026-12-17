/*
 * Draws the DS 2D and 3D engines with the PowerVR. See docs/dreamcast.md, "Video".
 *
 * gpu2d hands over its frame at V-blank (hw_ext_frame2d), gpu3d its polygons at line 214
 * (hw_ext_render3d). PvrGpu_Present draws them.
 *
 * Not supported: affine/extended BGs except direct color bitmaps, windows except for hiding OBJs
 * (obj_cuts), mosaic, display capture, display modes 2 and 3, shadow polygons, fog, edge marking,
 * toon shading, the clear image.
 */
#include <kos.h>
#include <dc/pvr.h>
#include <dc/sq.h>
#include <stdio.h>
#include <stdlib.h>
#include <stddef.h>
#include <unistd.h>
#include <string.h>

#include "hw.h"
#include "port/port.h"
#include "pvr_gpu.h"
#include "dc_hud.h"
#include "dc_flip.h"
#include "dc_vmu.h"

#define SCR_W 256
#define SCR_H 192

/* Engine register offsets (gpu2d.c) */
#define R_DISPCNT 0x00
#define R_BGCNT(n) (0x08 + 2 * (n))
#define R_BGHOFS(n) (0x10 + 4 * (n))
#define R_BGVOFS(n) (0x12 + 4 * (n))
#define R_BGPA(i) (0x20 + 0x10 * (i))
#define R_BGPB(i) (0x22 + 0x10 * (i))
#define R_BGPC(i) (0x24 + 0x10 * (i))
#define R_BGPD(i) (0x26 + 0x10 * (i))
#define R_WINH(n) (0x40 + 2 * (n))
#define R_WINV(n) (0x44 + 2 * (n))
#define R_WININ 0x48
#define R_WINOUT 0x4A
#define R_BLDCNT 0x50
#define R_BLDALPHA 0x52
#define R_BLDY 0x54
#define R_MASTERBRIGHT 0x6C

#define DC_BG0_3D 0x00000008u
#define DC_OBJ_1D 0x00000010u
#define DC_OBJ_BMP_256 0x00000020u
#define DC_OBJ_BMP_1D 0x00000040u
#define DC_FORCED_BLANK 0x00000080u
#define DC_OBJ_ON 0x00001000u

enum { BGK_NONE, BGK_TEXT, BGK_AFFINE, BGK_EXT, BGK_LARGE, BGK_3D };

#define LAYER_OBJ 4
#define LAYER_BD 5

/* 3D rendering registers (gpu3d.c), as byte offsets from 0x04000320 */
#define RR_CLEAR_COLOR 0x30

#define PT_ALPHA_REF 0x011C /* PowerVR register: punch-through alpha reference */

static u32 Reg16(const u32 *reg, u32 ofs) {
    return (reg[ofs >> 2] >> ((ofs & 2) * 8)) & 0xFFFF;
}

static u16 Rd16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}

/* DS BGR555 -> PowerVR ARGB1555, opaque */
static u32 argb1555(u32 c) {
    return 0x8000 | ((c & 31) << 10) | (c & 0x3E0) | ((c >> 10) & 31);
}

/* ==================================================================== */
/* VRAM pages                                                           */
/* ==================================================================== */

/* sGen counts scans of hw_vram_dirty; sPageGen is the scan that last found a page changed. Pages
 * are hashed, since the game rewrites most of VRAM with the same data every frame. */
static u32 sPageGen[HW_VRAM_PAGES];
static u32 sPageHash[HW_VRAM_PAGES][2];
/* Bilinear filtering for 3D textures that repeat (floors, walls). The rest is point sampled.
 * Both triggers + X toggles it, and the VMU remembers it. RH_PVR_FILTER=0/1 overrides. */
static int sWorldLinear = -1;
static u32 sFilterBits; /* the bilinear bits of a header's filter field (word 2) */

static BOOL world_linear(void) {
    if (sWorldLinear < 0) {
        const char *e = getenv("RH_PVR_FILTER");
        int card = DcVmu_WorldFilter();
        sWorldLinear = e ? atoi(e) != 0 : card >= 0 ? card : 1;
    }
    return sWorldLinear;
}

static BOOL world_texture(u8 clamp) { return clamp != PVR_UVCLAMP_UV; }

static u32 sGen = 1;
static u32 sPagesWritten, sPagesChanged; /* counted for RH_TRACE */
static u32 sChanges; /* pages found changed so far */
static u32 s3dSerial; /* counts changes of what the 3D layer shows */
static u32 sFHash[2]; /* hash of the last 2D frame latched (hw_ext_frame2d) */

/* Two running sums over words, like page_hash's. */
static void words_hash(const void *p, u32 bytes, u32 *h) {
    const u32 *w = (const u32 *)p;
    u32 a = h[0], b = h[1], i;
    for (i = 0; i < bytes / 4; i++) {
        u32 v = w[i];
        a = (a ^ v) * 0x01000193u;
        b = (b + v + i) * 0x5BD1E995u;
        b ^= b >> 13;
    }
    h[0] = a;
    h[1] = b;
}

static void page_hash(int page, u32 *h) {
    const u8 *p = hw_vram + ((u32)page << HW_VRAM_PAGE_SHIFT);
    u32 a = 0x811C9DC5u, b = 0x9747B28Cu;
    int i;
    if (((uintptr_t)p & 3) == 0) {
        const u32 *w = (const u32 *)p;
        for (i = 0; i < (1 << HW_VRAM_PAGE_SHIFT) / 4; i++) {
            u32 v = w[i];
            a = (a ^ v) * 0x01000193u;
            b = (b + v + (u32)i) * 0x5BD1E995u;
            b ^= b >> 13;
        }
    } else {
        for (i = 0; i < (1 << HW_VRAM_PAGE_SHIFT); i++) {
            a = (a ^ p[i]) * 0x01000193u;
            b = (b + p[i] + (u32)i) * 0x5BD1E995u;
            b ^= b >> 13;
        }
    }
    h[0] = a;
    h[1] = b;
}

static void scan_dirty(void) {
    int i;
    sGen++;
    for (i = 0; i < HW_VRAM_PAGES; i++) {
        if (hw_vram_dirty[i]) {
            u32 h[2];
            hw_vram_dirty[i] = 0;
            page_hash(i, h);
            sPagesWritten++;
            if (h[0] != sPageHash[i][0] || h[1] != sPageHash[i][1]) {
                sPageHash[i][0] = h[0];
                sPageHash[i][1] = h[1];
                sPageGen[i] = sGen;
                sPagesChanged++;
                sChanges++;
            }
        }
    }
}

static u32 page_gen(const u8 *p) {
    return p ? sPageGen[(u32)(p - hw_vram) >> HW_VRAM_PAGE_SHIFT] : 0;
}

typedef u8 *(*VramMap)(int e, u32 ofs);
static u8 *map_bg(int e, u32 o) { return vram_bg_ptr(e, o); }
static u8 *map_obj(int e, u32 o) { return vram_obj_ptr(e, o); }
static u8 *map_tex(int e, u32 o) { (void)e; return vram_tex_ptr(o); }
static u8 *map_texpal(int e, u32 o) { (void)e; return vram_texpal_ptr(o); }

/* The seed of a mapping signature (range_gen). It changes when all of VRAM is replaced. */
static u32 sig_seed(void) {
    return hw_vram_map_gen * 0x9E3779B1u + 1;
}

/* The newest page generation in a range of an engine's (or the texture) view of VRAM. Also
 * folds the pages that the range maps to into *sig. The game remaps banks every frame to
 * write them through LCDC, so a texture is only redone if its range maps elsewhere. */
static u32 range_gen(VramMap m, int e, u32 ofs, u32 len, u32 *sig) {
    u32 g = 0, a, end = ofs + len, s = *sig;
    for (a = ofs & ~((1u << HW_VRAM_PAGE_SHIFT) - 1); a < end; a += 1u << HW_VRAM_PAGE_SHIFT) {
        const u8 *p = m(e, a);
        u32 pg = page_gen(p);
        if (pg > g) g = pg;
        s = (s ^ (u32)(uintptr_t)p) * 0x01000193u;
    }
    *sig = s;
    return g;
}

/* TRUE if every page of the range is mapped. */
static BOOL range_mapped(VramMap m, u32 ofs, u32 len) {
    u32 a, end = ofs + len;
    for (a = ofs & ~((1u << HW_VRAM_PAGE_SHIFT) - 1); a < end; a += 1u << HW_VRAM_PAGE_SHIFT)
        if (!m(0, a)) return FALSE;
    return TRUE;
}

/* ==================================================================== */
/* PowerVR texture memory                                               */
/* ==================================================================== */

static u32 sTw[1024]; /* bits of x spread out to the even bits */
static u8 sTile8[64]; /* twiddled offset of texel (x, y) of an 8x8 block: [y * 8 + x] */

/* Twiddled index of texel (x, y) in a w x h texture (powers of two). */
static u32 tw_index(int x, int y, int w, int h) {
    int mn = w < h ? w : h;
    u32 m = (u32)mn - 1;
    return (sTw[y & m] | (sTw[x & m] << 1)) + (u32)(x / mn + y / mn) * (u32)mn * (u32)mn;
}

static void tex_free_old(void);

static pvr_ptr_t tex_alloc(u32 bytes) {
    pvr_ptr_t p = pvr_mem_malloc(bytes);
    if (!p) {
        tex_free_old();
        p = pvr_mem_malloc(bytes);
        if (!p) printf("[rhdc] PowerVR texture memory full (%lu bytes wanted)\n", (unsigned long)bytes);
    }
    return p;
}

/* Copies n bytes into texture memory. n is a multiple of 32 and both addresses are 32-byte
 * aligned. */
static void tex_write(pvr_ptr_t dst, const void *src, u32 n) {
    sq_cpy(dst, src, n);
}

static u8 sScratch[64 * 1024] __attribute__((aligned(32)));

/* RH_TRACE=1 prints every 30 frames what was converted and how long the hand-overs took. */
static struct {
    int on;
    u32 tiles, bgScans, bmpRows, objs, tex3d, texels3d, lists3d, polys3d, vtx3d;
    u64 ns2d, ns3d, nsWait, nsPresent;
    float area[3]; /* output pixels in the polygons' bounding boxes, by list */
} sStat = { -1 };
static int sStatList; /* list of the 2D header sent last */
static int sStatDump;
PvrGpuTotals gPvrTotals;

/* ==================================================================== */
/* Palettes                                                             */
/* ==================================================================== */

static u16 sPalOut[1024];
static BOOL sPalInit;

static void palette_upload(const u8 *pal) {
    int i;
    for (i = 0; i < 1024; i++) {
        u16 v = (i & 255) ? (u16)argb1555(Rd16(pal + i * 2)) : 0;
        if (v != sPalOut[i] || !sPalInit) {
            sPalOut[i] = v;
            pvr_set_pal_entry((u32)i, v);
        }
    }
    sPalInit = TRUE;
}

/* ==================================================================== */
/* Text BG layers                                                       */
/* ==================================================================== */

/* RH_FILL=0 turns off the fill-rate savings, for comparison: layers are drawn as
 * whole-screen punch-through quads, and every A3I5 and A5I3 polygon is blended. */
static BOOL fill_trim(void) {
    static int on = -1;
    if (on < 0) on = !(getenv("RH_FILL") && atoi(getenv("RH_FILL")) == 0);
    return on;
}

typedef struct BgTex {
    pvr_ptr_t tex;
    int w, h;
    u32 key, gen, sig; /* gen 0: never converted */
    u16 map[64 * 64]; /* the map entries the texture was made from */
    /* One bit per tile, one word per row: tiles that are not empty, and tiles without a
     * clear pixel. The tiles that are not empty lie in columns x0..x1-1 and rows y0..y1-1. */
    u64 some[64], full[64];
    int x0, y0, x1, y1;
} BgTex;

static BgTex sBg[2][4];

static void bg_text_update(int e, int bg, u32 cnt, u32 dispcnt) {
    BgTex *t = &sBg[e][bg];
    int size = (int)(cnt >> 14), w = (size & 1) ? 512 : 256, h = (size & 2) ? 512 : 256;
    u32 charBase = ((cnt >> 2) & 15) * 0x4000, scrBase = ((cnt >> 8) & 31) * 0x800;
    int is8 = (cnt & 0x80) != 0;
    u32 key = (cnt & 0xC0BC) | (e == 0 ? ((dispcnt >> 24) & 0x3F) << 16 : 0);
    int tx, ty, cols = w / 8, rows = h / 8;
    BOOL all = FALSE;
    static u8 buf[64] __attribute__((aligned(32)));

    if (e == 0) {
        charBase += ((dispcnt >> 24) & 7) * 0x10000;
        scrBase += ((dispcnt >> 27) & 7) * 0x10000;
    }
    if (!t->tex || t->w != w || t->h != h) {
        if (t->tex) pvr_mem_free(t->tex);
        t->w = w;
        t->h = h;
        t->tex = tex_alloc((u32)(w * h));
        if (!t->tex) return;
        all = TRUE;
    }
    {
        u32 sig = sig_seed(), g = range_gen(map_bg, e, scrBase, (u32)(cols * rows * 2), &sig);
        u32 gc = range_gen(map_bg, e, charBase, is8 ? 0x10000 : 0x8000, &sig);
        if (gc > g) g = gc;
        if (!t->gen || t->key != key || t->sig != sig) all = TRUE;
        if (!all && g <= t->gen) return;
        t->sig = sig;
    }

    sStat.bgScans++;
    for (ty = 0; ty < rows; ty++) {
        for (tx = 0; tx < cols; tx++) {
            int i = ty * cols + tx;
            u32 a = scrBase + (u32)((tx >> 5) + (ty >> 5) * (w >> 8)) * 0x800 + (u32)((ty & 31) * 32 + (tx & 31)) * 2;
            const u8 *mp = vram_bg_ptr(e, a);
            u16 ent = mp ? Rd16(mp) : 0;
            u32 tile = ent & 0x3FFu;
            const u8 *tp = vram_bg_ptr(e, charBase + tile * (is8 ? 64u : 32u));
            int x, y, set = 0;
            if (!all && ent == t->map[i] && page_gen(tp) <= t->gen) continue;
            t->map[i] = ent;
            sStat.tiles++;
            for (y = 0; y < 8; y++) {
                int py = (ent & 0x800) ? 7 - y : y;
                for (x = 0; x < 8; x++) {
                    int px = (ent & 0x400) ? 7 - x : x;
                    u8 v;
                    if (!tp) {
                        v = 0;
                    } else if (is8) {
                        v = tp[py * 8 + px];
                    } else {
                        u8 b = tp[py * 4 + (px >> 1)];
                        int idx = (px & 1) ? (b >> 4) : (b & 15);
                        v = idx ? (u8)(((ent >> 12) << 4) | idx) : 0;
                    }
                    buf[sTile8[y * 8 + x]] = v;
                    set += v != 0;
                }
            }
            t->some[ty] = (t->some[ty] & ~(1ull << tx)) | ((u64)(set != 0) << tx);
            t->full[ty] = (t->full[ty] & ~(1ull << tx)) | ((u64)(set == 64) << tx);
            tex_write((u8 *)t->tex + tw_index(tx * 8, ty * 8, w, h), buf, 64);
        }
    }
    {
        u64 any = 0;
        t->y0 = rows;
        t->y1 = 0;
        for (ty = 0; ty < rows; ty++) {
            if (!t->some[ty]) continue;
            any |= t->some[ty];
            if (ty < t->y0) t->y0 = ty;
            t->y1 = ty + 1;
        }
        t->x0 = t->x1 = 0;
        if (any) {
            for (t->x0 = 0; !(any >> t->x0 & 1); t->x0++) {}
            for (t->x1 = cols; !(any >> (t->x1 - 1) & 1); t->x1--) {}
        }
    }
    t->key = key;
    t->gen = sGen;
}

/* ==================================================================== */
/* Direct color bitmap BGs                                              */
/* ==================================================================== */

typedef struct BmpTex {
    pvr_ptr_t tex;
    int w, h;
    u32 base, gen, sig;
    int x0, y0, x1, y1; /* bounds of the pixels that are not clear */
    BOOL solid;         /* no clear pixel within those bounds */
} BmpTex;

static BmpTex sBmp[2][4];

static void bmp_size(u32 cnt, int *w, int *h) {
    int size = (int)(cnt >> 14);
    *w = size == 0 ? 128 : size == 1 ? 256 : 512;
    *h = size == 0 ? 128 : size == 3 ? 512 : 256;
}

static void bg_bmp_update(int e, int bg, u32 cnt) {
    BmpTex *t = &sBmp[e][bg];
    u32 base = ((cnt >> 8) & 31) * 0x4000;
    int w, h, y, x;
    bmp_size(cnt, &w, &h);
    if (!t->tex || t->w != w || t->h != h) {
        if (t->tex) pvr_mem_free(t->tex);
        t->w = w;
        t->h = h;
        t->tex = tex_alloc((u32)(w * h * 2));
        if (!t->tex) return;
        t->gen = 0;
    }
    {
        u32 sig = sig_seed(), g = range_gen(map_bg, e, base, (u32)(w * h * 2), &sig);
        if (t->gen && t->base == base && t->sig == sig && g <= t->gen) return;
        t->sig = sig;
    }
    t->x0 = w;
    t->y0 = h;
    t->x1 = t->y1 = 0;
    {
        u32 set = 0;
        for (y = 0; y < h; y++) {
            u16 *row = (u16 *)sScratch;
            const u8 *p = vram_bg_ptr(e, base + (u32)(y * w * 2));
            int first = w, last = -1;
            for (x = 0; x < w; x++) {
                u32 c = p ? Rd16(p + x * 2) : 0;
                if (c & 0x8000) {
                    row[x] = (u16)argb1555(c);
                    if (first == w) first = x;
                    last = x;
                    set++;
                } else {
                    row[x] = 0;
                }
            }
            if (last >= 0) {
                if (first < t->x0) t->x0 = first;
                if (last + 1 > t->x1) t->x1 = last + 1;
                if (y < t->y0) t->y0 = y;
                t->y1 = y + 1;
            }
            tex_write((u8 *)t->tex + y * w * 2, row, (u32)(w * 2));
        }
        t->solid = t->x1 > t->x0 && set == (u32)((t->x1 - t->x0) * (t->y1 - t->y0));
    }
    sStat.bmpRows += (u32)h;
    t->base = base;
    t->gen = sGen;
}

/* ==================================================================== */
/* OBJ textures                                                         */
/* ==================================================================== */

static const u8 kObjW[3][4] = { { 8, 16, 32, 64 }, { 16, 32, 32, 64 }, { 8, 8, 16, 32 } };
static const u8 kObjH[3][4] = { { 8, 16, 32, 64 }, { 8, 8, 16, 32 }, { 16, 32, 32, 64 } };

typedef struct ObjTex {
    u32 key, key2;
    pvr_ptr_t tex;
    u32 bytes;
    u32 gen, sig, used;
    int w, h;
    BOOL bmp;
} ObjTex;

#define OBJ_CACHE 512
static ObjTex sObjCache[OBJ_CACHE];
static u32 sFrame; /* frames handed over so far */

/* The VRAM range of an OBJ's texels. */
static void obj_range(u32 dispcnt, u32 a0, u32 a2, int w, int h, u32 *ofs, u32 *len) {
    u32 tile = a2 & 0x3FFu;
    int mode = (int)((a0 >> 10) & 3), is8 = (a0 & 0x2000) != 0;
    if (mode == 3) {
        if (dispcnt & DC_OBJ_BMP_1D) {
            *ofs = tile * (128u << ((dispcnt >> 22) & 1));
            *len = (u32)(w * h * 2);
        } else if (dispcnt & DC_OBJ_BMP_256) {
            *ofs = (tile & 0x1F) * 0x10 + (tile & 0x3E0) * 0x80;
            *len = (u32)((h - 1) * 512 + w * 2);
        } else {
            *ofs = (tile & 0x0F) * 0x10 + (tile & 0x3F0) * 0x80;
            *len = (u32)((h - 1) * 256 + w * 2);
        }
    } else if (dispcnt & DC_OBJ_1D) {
        *ofs = tile << (5 + ((dispcnt >> 20) & 3));
        *len = (u32)(w * h / (is8 ? 1 : 2));
    } else {
        *ofs = tile * 32;
        *len = (u32)((h / 8 - 1) * 1024 + (w / 8) * (is8 ? 64 : 32));
    }
}

static void obj_convert(int e, u32 dispcnt, u32 a0, u32 a2, ObjTex *t) {
    int w = t->w, h = t->h, mode = (int)((a0 >> 10) & 3), is8 = (a0 & 0x2000) != 0;
    u32 tile = a2 & 0x3FFu;
    if (mode == 3) {
        u16 *out = (u16 *)sScratch;
        u32 ofs, len;
        int x, y;
        obj_range(dispcnt, a0, a2, w, h, &ofs, &len);
        for (y = 0; y < h; y++) {
            u32 rowOfs = ofs + (u32)y * ((dispcnt & DC_OBJ_BMP_1D) ? (u32)w * 2 : (dispcnt & DC_OBJ_BMP_256) ? 512u : 256u);
            const u8 *p = vram_obj_ptr(e, rowOfs);
            for (x = 0; x < w; x++) {
                u32 c = p ? Rd16(p + x * 2) : 0;
                out[tw_index(x, y, w, h)] = (u16)((c & 0x8000) ? argb1555(c) : 0);
            }
        }
        tex_write(t->tex, out, (u32)(w * h * 2));
    } else {
        u8 *out = sScratch;
        int tx, ty, x, y;
        u32 pal = (a2 >> 12) << 4;
        for (ty = 0; ty < h / 8; ty++) {
            for (tx = 0; tx < w / 8; tx++) {
                u32 addr;
                const u8 *p;
                u32 base = tw_index(tx * 8, ty * 8, w, h);
                if (dispcnt & DC_OBJ_1D)
                    addr = (tile << (5 + ((dispcnt >> 20) & 3))) + (u32)(ty * (w >> 3) + tx) * (is8 ? 64u : 32u);
                else
                    addr = tile * 32 + (u32)ty * 1024 + (u32)tx * (is8 ? 64u : 32u);
                p = vram_obj_ptr(e, addr);
                for (y = 0; y < 8; y++) {
                    for (x = 0; x < 8; x++) {
                        u8 v = 0;
                        if (p && is8) {
                            v = p[y * 8 + x];
                        } else if (p) {
                            u8 b = p[y * 4 + (x >> 1)];
                            int idx = (x & 1) ? (b >> 4) : (b & 15);
                            v = idx ? (u8)(pal | (u32)idx) : 0;
                        }
                        out[base + sTile8[y * 8 + x]] = v;
                    }
                }
            }
        }
        tex_write(t->tex, out, (u32)(w * h));
    }
}

/* The up-to-date texture of OAM entry (a0, a1, a2) of engine e, or NULL. */
static ObjTex *obj_tex(int e, u32 dispcnt, u32 a0, u32 a1, u32 a2) {
    int shape = (int)(a0 >> 14), size = (int)(a1 >> 14);
    int w = kObjW[shape][size], h = kObjH[shape][size];
    int mode = (int)((a0 >> 10) & 3), is8 = (a0 & 0x2000) != 0, bmp = mode == 3;
    u32 key = (u32)e | ((u32)bmp << 1) | ((u32)is8 << 2) | ((a2 & 0x3FF) << 3) |
              ((bmp || is8) ? 0 : ((a2 >> 12) << 13)) | ((u32)shape << 17) | ((u32)size << 19) | (1u << 31);
    u32 key2 = dispcnt & 0x00700070u;
    u32 hsh = (key * 2654435761u) >> 23, ofs, len, i;
    ObjTex *t = NULL, *victim = NULL;
    for (i = 0; i < 8; i++) {
        ObjTex *c = &sObjCache[(hsh + i) & (OBJ_CACHE - 1)];
        if (c->key == key && c->key2 == key2) {
            t = c;
            break;
        }
        if (!victim || c->used < victim->used) victim = c;
    }
    if (!t) {
        if (victim->key && victim->used + 2 >= sFrame) return NULL; /* all in use */
        t = victim;
        if (t->tex) pvr_mem_free(t->tex);
        memset(t, 0, sizeof *t);
        t->w = w;
        t->h = h;
        t->bmp = bmp;
        t->bytes = (u32)(w * h * (bmp ? 2 : 1));
        t->tex = tex_alloc(t->bytes);
        if (!t->tex) return NULL;
        t->key = key;
        t->key2 = key2;
    }
    t->used = sFrame;
    obj_range(dispcnt, a0, a2, w, h, &ofs, &len);
    {
        u32 sig = sig_seed(), g = range_gen(map_obj, e, ofs, len, &sig);
        if (!t->gen || t->sig != sig || g > t->gen) {
            obj_convert(e, dispcnt, a0, a2, t);
            sStat.objs++;
            t->gen = sGen;
            t->sig = sig;
        }
    }
    return t;
}

/* ==================================================================== */
/* 3D textures                                                          */
/* ==================================================================== */

typedef struct TexEntry {
    u32 key, pltt;
    pvr_ptr_t tex;
    u32 bytes;
    int w, h;
    u32 fmt; /* PVR_TXRFMT_* */
    BOOL transparent; /* has texels with alpha 0: opaque polygons go to the punch-through list */
    BOOL alpha;       /* ARGB4444 (the DS's A3I5 and A5I3) */
    BOOL soft;        /* has partly transparent texels: its polygons are blended */
    /* The texture as a grid of up to 32x32 blocks of 1 << bs texels a side, one bit per
     * block and one word per row: blocks with a texel that is not clear, and blocks with
     * only opaque texels (quad_cover). */
    u32 some[32], full[32];
    u8 bs;
    u32 gen, sig, used;
    u32 checked; /* the hand-over (sRender) that last compared it with VRAM */
    u32 counted; /* the hand-over that last counted it as to be converted (tex_ready) */
    pvr_ptr_t prev; /* its texture memory before the last conversion (tex_fresh), or NULL */
    u32 param; /* the TEXIMAGE_PARAM last asked for */
    /* its blocks have been written (tex_predict) and tex_ahead should convert it */
    BOOL awaited;
    u32 sum; /* tex_sum of the bytes it was converted from */
    u32 sumNow, sumAt; /* tex_sum of what VRAM has now, taken in hand-over sumAt */
} TexEntry;

#define TEX_CACHE 512
static TexEntry sTexCache[TEX_CACHE];
static u32 sRender; /* 3D lists handed over so far */
static u8 *sTexPage[32], *sPalPage[6];

static u8 tex8(u32 a) {
    const u8 *p = sTexPage[(a >> 14) & 31];
    return p ? p[a & 0x3FFF] : 0;
}

static u16 tex16(u32 a) {
    const u8 *p = sTexPage[(a >> 14) & 31];
    return p ? Rd16(p + (a & 0x3FFE)) : 0;
}

static u16 pal16(u32 a) {
    const u8 *p = (a >> 14) < 6 ? sPalPage[a >> 14] : NULL;
    return p ? (u16)(Rd16(p + (a & 0x3FFE)) & 0x7FFF) : 0;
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

static u16 argb4444(u32 c, int a5) {
    return (u16)(((a5 >> 1) << 12) | (((c & 31) >> 1) << 8) | ((((c >> 5) & 31) >> 1) << 4) | (((c >> 10) & 31) >> 1));
}

/* One texel of a DS texture as ARGB1555, or ARGB4444 for formats 1 and 6. */
static u16 tex_texel(int fmt, u32 addr, u32 pal, int w, BOOL col0, int s, int t) {
    u32 texel = (u32)t * (u32)w + (u32)s;
    switch (fmt) {
    case 1: {
        u8 v = tex8(addr + texel);
        int a = v >> 5;
        return argb4444(pal16(pal + (v & 31) * 2u), (a << 2) | (a >> 1));
    }
    case 2: {
        int v = (tex8(addr + (texel >> 2)) >> ((texel & 3) * 2)) & 3;
        return (v == 0 && col0) ? 0 : (u16)argb1555(pal16(pal + (u32)v * 2));
    }
    case 3: {
        int v = (tex8(addr + (texel >> 1)) >> ((texel & 1) * 4)) & 15;
        return (v == 0 && col0) ? 0 : (u16)argb1555(pal16(pal + (u32)v * 2));
    }
    case 4: {
        int v = tex8(addr + texel);
        return (v == 0 && col0) ? 0 : (u16)argb1555(pal16(pal + (u32)v * 2));
    }
    case 5: {
        u32 blk = addr + ((u32)(t >> 2) * (u32)(w >> 2) + (u32)(s >> 2)) * 4;
        int code = (tex8(blk + (u32)(t & 3)) >> ((s & 3) * 2)) & 3;
        u32 iaddr = 0x20000 + ((blk & 0x1FFFF) >> 1) + ((((blk >> 17) & 3) == 2) ? 0x10000 : 0);
        u16 info = tex16(iaddr);
        u32 base = pal + (u32)(info & 0x3FFF) * 4;
        int mode = info >> 14;
        if (code < 2 || mode == 2) return (u16)argb1555(pal16(base + (u32)code * 2));
        switch (mode) {
        case 0: return code == 3 ? 0 : (u16)argb1555(pal16(base + 4));
        case 1: return code == 3 ? 0 : (u16)argb1555(mix555(pal16(base), pal16(base + 2), 1, 1));
        default:
            return (u16)argb1555(code == 2 ? mix555(pal16(base), pal16(base + 2), 5, 3)
                                           : mix555(pal16(base), pal16(base + 2), 3, 5));
        }
    }
    case 6: {
        u8 v = tex8(addr + texel);
        return argb4444(pal16(pal + (v & 7) * 2u), v >> 3);
    }
    default: {
        u16 v = tex16(addr + texel * 2);
        return (v & 0x8000) ? (u16)argb1555(v) : 0;
    }
    }
}

static void tex_ranges(int fmt, u32 addr, u32 pal, int w, int h, u32 *tlen, u32 *plen) {
    static const u8 kBits[8] = { 0, 8, 2, 4, 8, 2, 8, 16 };
    static const u16 kPal[8] = { 0, 32, 4, 16, 256, 0, 8, 0 };
    *tlen = (u32)(w * h) * kBits[fmt] / 8;
    *plen = (u32)kPal[fmt] * 2;
    if (fmt == 5) *plen = 0x8000; /* each block has its own palette index, so any address is possible */
    (void)addr;
    (void)pal;
}

/* Converts a block of format 5: 4x4 texels of two bits, with two or four colors of its own. */
static void tex_block5(u32 blk, u32 pal, u16 *out, int w) {
    u32 iaddr = 0x20000 + ((blk & 0x1FFFF) >> 1) + ((((blk >> 17) & 3) == 2) ? 0x10000 : 0);
    u16 info = tex16(iaddr), c[4];
    u32 base = pal + (u32)(info & 0x3FFF) * 4;
    int mode = info >> 14, x, y;
    u16 c0 = pal16(base), c1 = pal16(base + 2);
    c[0] = (u16)argb1555(c0);
    c[1] = (u16)argb1555(c1);
    switch (mode) {
    case 0:
        c[2] = (u16)argb1555(pal16(base + 4));
        c[3] = 0;
        break;
    case 1:
        c[2] = (u16)argb1555(mix555(c0, c1, 1, 1));
        c[3] = 0;
        break;
    case 2:
        c[2] = (u16)argb1555(pal16(base + 4));
        c[3] = (u16)argb1555(pal16(base + 6));
        break;
    default:
        c[2] = (u16)argb1555(mix555(c0, c1, 5, 3));
        c[3] = (u16)argb1555(mix555(c0, c1, 3, 5));
        break;
    }
    for (y = 0; y < 4; y++) {
        u32 b = tex8(blk + (u32)y);
        for (x = 0; x < 4; x++, b >>= 2) out[y * w + x] = c[b & 3];
    }
}

/* Colors transparent texels like their opaque neighbours, or filtering gives cut-outs dark edges.
 * wrapX/wrapY: the texture repeats that way. */
static void tex_bleed(u16 *px, int w, int h, BOOL wrapX, BOOL wrapY) {
    int x, y, dx, dy;
    for (y = 0; y < h; y++) {
        for (x = 0; x < w; x++) {
            u32 r = 0, g = 0, b = 0, k = 0;
            if (px[y * w + x] & 0x8000) continue;
            for (dy = -1; dy <= 1; dy++) {
                int yy = y + dy;
                if (yy < 0 || yy >= h) {
                    if (!wrapY) continue;
                    yy = (yy + h) % h;
                }
                for (dx = -1; dx <= 1; dx++) {
                    int xx = x + dx;
                    u32 v;
                    if (xx < 0 || xx >= w) {
                        if (!wrapX) continue;
                        xx = (xx + w) % w;
                    }
                    v = px[yy * w + xx];
                    if (!(v & 0x8000)) continue;
                    r += (v >> 10) & 31;
                    g += (v >> 5) & 31;
                    b += v & 31;
                    k++;
                }
            }
            if (k) px[y * w + x] = (u16)(((r / k) << 10) | ((g / k) << 5) | (b / k));
        }
    }
}

/* Converts a whole texture into texture memory. For speed a row that lies within one VRAM
 * page goes through a table of the format's colors, and format 5 is done a block at a time.
 * RT_DEFINES=-DRT_TEXCHECK compares every texel with tex_texel. */
static void tex_convert(TexEntry *t, int fmt, u32 addr, u32 pal, u32 param) {
    static const u8 kPerByte[8] = { 0, 0, 2, 1, 0, 0, 0, 0 }; /* log2 of the texels per byte */
    BOOL col0 = (param >> 29) & 1;
    /* A repeated ARGB1555 texture needs tex_bleed, which works on the whole texture. If it
     * is larger than the scratch buffer (256x256) it gets one of its own. Other textures
     * are converted in pieces. */
    BOOL bleed = ((param >> 16) & 3) != 0 && fmt != 1 && fmt != 6;
    int w = t->w, h = t->h, rows = (int)(sizeof sScratch / (u32)(w * 2)), y0, y, x;
    u16 lut[256], all = 0xFFFF, *big = NULL;
    u32 alphas = 0; /* ARGB4444: one bit for each alpha value that occurs */
    int vis = fmt == 1 || fmt == 6 ? 12 : 15; /* shifting a clear texel right by this gives 0 */
    u16 opq = fmt == 1 || fmt == 6 ? 15 : 1;  /* and an opaque one this */
    if (rows > h) rows = h;
    for (t->bs = 0; ((w > h ? w : h) >> t->bs) > 32; t->bs++) {}
    memset(t->some, 0, sizeof t->some);
    memset(t->full, 0xFF, sizeof t->full);
    if (bleed && rows < h) {
        big = (u16 *)malloc((size_t)w * (size_t)h * 2);
        if (big) rows = h;
        else bleed = FALSE;
    }
    if (fmt == 1) {
        for (x = 0; x < 256; x++) lut[x] = argb4444(pal16(pal + (u32)(x & 31) * 2), ((x >> 5) << 2) | (x >> 6));
    } else if (fmt == 6) {
        for (x = 0; x < 256; x++) lut[x] = argb4444(pal16(pal + (u32)(x & 7) * 2), x >> 3);
    } else if (fmt >= 2 && fmt <= 4) {
        int n = fmt == 2 ? 4 : fmt == 3 ? 16 : 256;
        for (x = 0; x < n; x++) lut[x] = (x == 0 && col0) ? 0 : (u16)argb1555(pal16(pal + (u32)x * 2));
    }
    for (y0 = 0; y0 < h; y0 += rows) {
        u16 *out = big ? big : (u16 *)sScratch;
        int n = h - y0 < rows ? h - y0 : rows;
        if (fmt == 5) {
            for (y = 0; y < n; y += 4)
                for (x = 0; x < w; x += 4)
                    tex_block5(addr + ((u32)((y0 + y) >> 2) * (u32)(w >> 2) + (u32)(x >> 2)) * 4, pal, out + y * w + x, w);
        } else {
            for (y = 0; y < n; y++) {
                u16 *o = out + y * w;
                u32 texel = (u32)(y0 + y) * (u32)w;
                u32 a = addr + (fmt == 7 ? texel * 2 : texel >> kPerByte[fmt]);
                u32 len = fmt == 7 ? (u32)w * 2 : (u32)w >> kPerByte[fmt];
                const u8 *p = sTexPage[(a >> 14) & 31];
                if (!p || (a & 0x3FFF) + len > 0x4000) {
                    for (x = 0; x < w; x++) o[x] = tex_texel(fmt, addr, pal, w, col0, x, y0 + y);
                    continue;
                }
                p += a & 0x3FFF;
                switch (fmt) {
                case 2:
                    for (x = 0; x < w; x += 4) {
                        u32 b = *p++;
                        o[x] = lut[b & 3];
                        o[x + 1] = lut[(b >> 2) & 3];
                        o[x + 2] = lut[(b >> 4) & 3];
                        o[x + 3] = lut[b >> 6];
                    }
                    break;
                case 3:
                    for (x = 0; x < w; x += 2) {
                        u32 b = *p++;
                        o[x] = lut[b & 15];
                        o[x + 1] = lut[b >> 4];
                    }
                    break;
                case 7:
                    for (x = 0; x < w; x++) {
                        u32 v = Rd16(p + x * 2);
                        o[x] = (v & 0x8000) ? (u16)argb1555(v) : 0;
                    }
                    break;
                default:
                    for (x = 0; x < w; x++) o[x] = lut[p[x]];
                    break;
                }
            }
        }
        for (y = 0; y < n; y++) {
            const u16 *o = out + y * w;
            u32 sm = 0, fl = 0xFFFFFFFFu;
            for (x = 0; x < w; x++) {
                u16 a = (u16)(o[x] >> vis);
                if (a) sm |= 1u << (x >> t->bs);
                if (a != opq) fl &= ~(1u << (x >> t->bs));
            }
            t->some[(y0 + y) >> t->bs] |= sm;
            t->full[(y0 + y) >> t->bs] &= fl;
        }
        if (fmt == 1 || fmt == 6)
            for (x = 0; x < n * w; x++) alphas |= 1u << (out[x] >> 12);
        else
            for (x = 0; x < n * w; x++) all &= out[x];
#ifdef RT_TEXCHECK
        {
            static u32 sChecked, sWrong, sTextures;
            for (y = 0; y < n; y++)
                for (x = 0; x < w; x++)
                    if (out[y * w + x] != tex_texel(fmt, addr, pal, w, col0, x, y0 + y)) sWrong++;
            sChecked += (u32)(n * w);
            if (y0 + n >= h && (sWrong || !(++sTextures & 0x3F)))
                printf("[rhdc] texture check: %u of %u texels differ (format %d)\n",(unsigned)sWrong, (unsigned)sChecked, fmt);
        }
#endif
        if (bleed && !(all & 0x8000)) tex_bleed(out, w, n, (param >> 16) & 1, (param >> 17) & 1);
        tex_write((u8 *)t->tex + y0 * w * 2, out, (u32)(n * w * 2));
    }
    free(big);
    /* An A3I5 or A5I3 texture whose texels are all clear or opaque, as on many panels, is
     * drawn like the other formats. The translucent list is the slowest for the PowerVR to
     * fill. */
    if (fmt == 1 || fmt == 6) {
        t->soft = (alphas & 0x7FFEu) != 0 || !fill_trim();
        t->transparent = !t->soft && (alphas & 1u);
    } else {
        t->soft = FALSE;
        t->transparent = !(all & 0x8000);
    }
}

/* The last polygon's texture, because runs of polygons share one. */
static struct {
    u32 param, pltt, render;
    TexEntry *t;
} sTexLast;

/*
 * Changed textures go to new memory, because the PowerVR may still be drawing the old one. The old
 * copy is freed three hand-overs and four frames later. Out of memory: convert in place.
 */
#define TEX_RETIRED 64
static struct {
    pvr_ptr_t p;
    u32 render, frame;
} sTexRetired[TEX_RETIRED];

static void tex_retired_free(void) {
    int i;
    for (i = 0; i < TEX_RETIRED; i++) {
        if (sTexRetired[i].p && sRender >= sTexRetired[i].render + 3 && sFrame >= sTexRetired[i].frame + 4) {
            pvr_mem_free(sTexRetired[i].p);
            sTexRetired[i].p = NULL;
        }
    }
}

static void tex_fresh(TexEntry *t) {
    pvr_ptr_t n;
    int i;
    for (i = 0; i < TEX_RETIRED && sTexRetired[i].p; i++) {}
    if (i == TEX_RETIRED) return;
    n = pvr_mem_malloc(t->bytes);
    if (!n) return;
    sTexRetired[i].p = t->tex;
    sTexRetired[i].render = sRender;
    sTexRetired[i].frame = sFrame;
    t->prev = t->tex;
    t->tex = n;
}

/* Converting a whole load at once takes over 100 ms. Past TEX_LOAD texels, do TEX_BUDGET per
 * hand-over and hold the picture until done. sTexOver: some were left over. */
#define TEX_BUDGET 64000u
#define TEX_LOAD 200000u /* texels to convert that count as a load */
#define TEX_HOLD_MAX 40 /* consecutive hand-overs that may leave textures; then all are converted */
static BOOL sTexLimit, sTexOver, sTexCount;
static BOOL sTexPredict; /* tex_get only makes the cache entry (tex_predict) */

/* Checksum of a texture's texels, block words and palette. A page's generation also changes when
 * something else in its 512 bytes does. */
static void range_sum(VramMap m, u32 ofs, u32 len, u32 *h) {
    const u32 page = 1u << HW_VRAM_PAGE_SHIFT;
    u32 a = ofs, end = ofs + len;
    while (a < end) {
        const u8 *p = m(0, a & ~(page - 1));
        u32 n = page - (a & (page - 1));
        if (n > end - a) n = end - a;
        if (p) words_hash(p + (a & (page - 1)), n, h);
        else h[0] = (h[0] ^ 0x5A5A5A5Au) * 0x01000193u;
        a += n;
    }
}

static u32 tex_sum(int fmt, u32 addr, u32 pal, u32 tlen, u32 plen) {
    u32 h[2];
    h[0] = 0x811C9DC5u;
    h[1] = 0x9747B28Cu;
    range_sum(map_tex, addr, tlen, h);
    if (fmt == 5) range_sum(map_tex, 0x20000 + ((addr & 0x1FFFF) >> 1) + ((addr >> 17) == 2 ? 0x10000 : 0), tlen / 2, h);
    if (plen) range_sum(map_texpal, pal, plen, h);
    return h[0] ^ h[1] * 0x9E3779B1u;
}
static void tex_learn(u32 param, u32 pal);
static u32 sTexSpent, sTexNeed;
static int sTexHeld; /* consecutive hand-overs that left textures */

static TexEntry *tex_get(u32 param, u32 pltt) {
    int fmt = (int)((param >> 26) & 7), w = 8 << ((param >> 20) & 7), h = 8 << ((param >> 23) & 7);
    u32 key = param & 0x3FF0FFFFu, addr = (param & 0xFFFF) << 3;
    u32 pal = fmt == 7 ? 0 : (fmt == 2 ? (pltt & 0x1FFF) << 3 : (pltt & 0x1FFF) << 4);
    u32 hsh = ((key ^ (pal * 0x9E3779B1u)) * 2654435761u) >> 23, tlen, plen, i;
    TexEntry *t = NULL, *victim = NULL;
    if (!sTexPredict && sTexLast.t && sTexLast.render == sRender && sTexLast.param == param && sTexLast.pltt == pltt)
        return sTexLast.t;
    for (i = 0; i < 8; i++) {
        TexEntry *c = &sTexCache[(hsh + i) & (TEX_CACHE - 1)];
        if (c->key == key && c->pltt == pal && c->tex) {
            t = c;
            break;
        }
        if (!victim || c->used < victim->used) victim = c;
    }
    tex_ranges(fmt, addr, pal, w, h, &tlen, &plen);
    if (!t) {
        if (victim->tex && victim->used + 2 >= sRender) return NULL;
        t = victim;
        if (t->tex) pvr_mem_free(t->tex);
        memset(t, 0, sizeof *t);
        t->w = w;
        t->h = h;
        t->bytes = (u32)(w * h * 2);
        t->tex = tex_alloc(t->bytes);
        if (!t->tex) return NULL;
        t->key = key;
        t->pltt = pal;
        t->alpha = fmt == 1 || fmt == 6;
        t->fmt = (t->alpha ? PVR_TXRFMT_ARGB4444 : PVR_TXRFMT_ARGB1555) | PVR_TXRFMT_NONTWIDDLED;
        if (!sTexPredict) tex_learn(param, pal);
    }
    t->used = sRender;
    t->param = param;
    if (sTexPredict) return t;
    /* count a texture once per hand-over, however many polygons use it */
    if (sTexCount && t->counted == sRender) return t;
    sTexLast.param = param;
    sTexLast.pltt = pltt;
    sTexLast.render = sRender;
    sTexLast.t = t;
    /* page generations change once a frame, so check a texture once per hand-over */
    if (t->gen && t->checked == sRender) return t;
    t->checked = sRender;
    {
        u32 sig = sig_seed(), g = range_gen(map_tex, 0, addr, tlen, &sig), g2 = 0;
        if (fmt == 5) g2 = range_gen(map_tex, 0, 0x20000, 0x20000, &sig);
        if (g2 > g) g = g2;
        if (plen) g2 = range_gen(map_texpal, 0, pal, plen, &sig);
        if (g2 > g) g = g2;
        /* a bank is mapped elsewhere while the game writes to it: keep the texture as it is */
        if (t->gen && (!range_mapped(map_tex, addr, tlen) || (plen && fmt != 5 && !range_mapped(map_texpal, pal, plen))))
            return t;
        if (!t->gen || t->sig != sig || g > t->gen) {
            u32 sum = 0;
            /* VRAM does not change during a hand-over, so one sum is enough. When only
             * counting, a texture that was never made needs none. */
            if (t->gen || !sTexCount) {
                if (t->sumAt != sRender) {
                    t->sumNow = tex_sum(fmt, addr, pal, tlen, plen);
                    t->sumAt = sRender;
                }
                sum = t->sumNow;
            }
            if (t->gen && sum == t->sum) { /* its pages were written, but not the bytes it is made from */
                t->gen = sGen;
                t->sig = sig;
                return t;
            }
            if (sTexCount) { /* only counting what there is to convert */
                if (t->counted != sRender) sTexNeed += (u32)(t->w * t->h);
                t->counted = sRender;
                t->checked = 0;
                sTexLast.t = NULL;
                return t;
            }
            if (sTexLimit && sTexSpent >= TEX_BUDGET) {
                sTexOver = TRUE;
                t->checked = 0;
                sTexLast.t = NULL;
                return t;
            }
            sTexSpent += (u32)(t->w * t->h);
            t->awaited = FALSE;
            if (t->gen) tex_fresh(t);
            tex_convert(t, fmt, addr, pal, param);
            sStat.tex3d++;
            sStat.texels3d += (u32)(t->w * t->h);
            t->gen = sGen;
            t->sig = sig;
            t->sum = sum;
        }
    }
    return t;
}

/*
 * Converts textures while a load is still running. port/tv/vram.c reports each block the game
 * allocates (hw_ext_vram_block), and blocks are named by a checksum of their contents.
 * - tex_learn: remembers which textures were drawn from a block
 * - tex_predict: queues those textures when the block turns up again
 * - tex_ahead: converts the queue, AHEAD_BUDGET texels per picture
 * A wrong guess only wastes the conversion, as tex_get still checks VRAM.
 */
#define AHEAD_BUDGET 32000u
#define BLOCKS 256
#define LEARNED 2048
#define SAME_NAME 4 /* blocks of the same name a texture is guessed in, such as equal palettes */
typedef struct VramBlock {
    u32 name;      /* 0: not identified yet */
    u32 addr, len; /* len 0: none */
    u32 gen;       /* sGen when it was placed; its contents are written after that */
    u32 seen;      /* its range's generation at the last picture */
} VramBlock;
typedef struct TexLearned {
    u32 texName, palName; /* texName 0: none */
    u32 texOff, palOff;
    u32 bits; /* TEXIMAGE_PARAM without the address */
} TexLearned;
static VramBlock sBlock[2][BLOCKS];
static TexLearned sLearned[LEARNED];
static int sBlocksUnnamed; /* blocks placed since tex_ahead last found all of them named */
static BOOL sAwaited;      /* some cache entry may be awaited */
static u32 sLearnedCount, sLearnedNot; /* RH_TEXLOG */

static VramBlock *block_at(int pltt, u32 addr) {
    int i;
    for (i = 0; i < BLOCKS; i++) {
        VramBlock *b = &sBlock[pltt][i];
        if (b->len && addr - b->addr < b->len) return b;
    }
    return NULL;
}

/* A block's name: a sum over its bytes and length, or 0 while part of it is not mapped. */
static u32 block_name(int pltt, const VramBlock *b) {
    VramMap m = pltt ? map_texpal : map_tex;
    const u32 page = 1u << HW_VRAM_PAGE_SHIFT;
    u32 h[2], a = b->addr, end = b->addr + b->len;
    h[0] = 0x811C9DC5u ^ b->len;
    h[1] = 0x9747B28Cu;
    while (a < end) {
        const u8 *p = m(0, a & ~(page - 1));
        u32 n = page - (a & (page - 1));
        if (!p) return 0;
        if (n > end - a) n = end - a;
        words_hash(p + (a & (page - 1)), n, h);
        a += n;
    }
    return (h[0] ^ h[1] * 0x9E3779B1u) | 1;
}

/* Remembers where a texture drawn for the first time lies within its blocks. */
static void tex_learn(u32 param, u32 pal) {
    int fmt = (int)((param >> 26) & 7);
    u32 addr = (param & 0xFFFF) << 3, h, i;
    VramBlock *tb = block_at(0, addr), *pb = fmt == 7 ? NULL : block_at(1, pal);
    TexLearned l;
    if (tb && !tb->name) tb->name = block_name(0, tb);
    if (pb && !pb->name) pb->name = block_name(1, pb);
    if (!tb || !tb->name || (fmt != 7 && (!pb || !pb->name))) {
        sLearnedNot++;
        return;
    }
    l.texName = tb->name;
    l.texOff = addr - tb->addr;
    l.palName = pb ? pb->name : 0;
    l.palOff = pb ? pal - pb->addr : 0;
    l.bits = param & ~0xFFFFu;
    h = (l.texName ^ l.texOff * 0x9E3779B1u ^ l.palName * 0x85EBCA6Bu ^ l.palOff ^ l.bits) * 2654435761u >> 21;
    for (i = 0; i < 16; i++) {
        TexLearned *e = &sLearned[(h + i) & (LEARNED - 1)];
        if (!e->texName) {
            *e = l;
            sLearnedCount++;
            return;
        }
        if (memcmp(e, &l, sizeof l) == 0) return;
    }
    sLearned[h & (LEARNED - 1)] = l; /* the table is full here: replace an older entry */
}

/* Makes the cache entry of a texture known by its blocks and marks it as awaited. */
static void tex_predict(const TexLearned *l, const VramBlock *tb, const VramBlock *pb) {
    int fmt = (int)((l->bits >> 26) & 7);
    u32 addr = tb->addr + l->texOff, pal = pb ? pb->addr + l->palOff : 0;
    TexEntry *t;
    if (l->texOff >= tb->len || (pb && l->palOff >= pb->len) || (addr >> 3) > 0xFFFF) return;
    sTexPredict = TRUE;
    t = tex_get(l->bits | (addr >> 3), fmt == 2 ? pal >> 3 : pal >> 4);
    sTexPredict = FALSE;
    sTexLast.t = NULL;
    if (!t) return;
    t->awaited = TRUE;
    sAwaited = TRUE;
}

/* A block has got its name: predict the textures learned under it whose other block is
 * named too. */
static void block_known(int pltt, const VramBlock *b) {
    int i, j, n;
    for (i = 0; i < LEARNED; i++) {
        const TexLearned *l = &sLearned[i];
        if (!l->texName || (pltt ? l->palName : l->texName) != b->name) continue;
        if (!pltt && !l->palName) {
            tex_predict(l, b, NULL);
            continue;
        }
        for (j = 0, n = 0; j < BLOCKS && n < SAME_NAME; j++) {
            const VramBlock *o = &sBlock[!pltt][j];
            if (!o->len || o->name != (pltt ? l->texName : l->palName)) continue;
            n++;
            if (pltt) tex_predict(l, o, b);
            else tex_predict(l, b, o);
        }
    }
}

void hw_ext_vram_block(int pltt, u32 key) {
    static int next[2];
    u32 addr = (key & 0xFFFF) << 3, len = pltt ? ((key >> 16) & 0xFFFF) << 3 : ((key >> 16) & 0x7FFF) << 4;
    VramBlock *b = NULL;
    int i;
    pltt = pltt != 0;
    if (!len) return;
    /* blocks it overlaps are gone */
    for (i = 0; i < BLOCKS; i++) {
        VramBlock *o = &sBlock[pltt][i];
        if (o->len && addr < o->addr + o->len && o->addr < addr + len) o->len = 0;
        if (!o->len && !b) b = o;
    }
    if (!b) {
        b = &sBlock[pltt][next[pltt]];
        next[pltt] = (next[pltt] + 1) % BLOCKS;
    }
    /* ignore what was written there before it was placed */
    scan_dirty();
    b->name = 0;
    b->addr = addr;
    b->len = len;
    b->gen = b->seen = sGen;
    sBlocksUnnamed++;
}

static void tex_ahead(void) {
    static int log = -1;
    u32 spent = 0, made = 0;
    int i, pltt, unnamed = 0;
    BOOL left = FALSE;
    if ((!sBlocksUnnamed && !sAwaited) || sTexHeld || timer_ns_gettime64() > Port_FrameDueNs()) return;
    scan_dirty();
    for (i = 0; i < 32; i++) sTexPage[i] = vram_tex_ptr((u32)i << 14);
    for (i = 0; i < 6; i++) sPalPage[i] = vram_texpal_ptr((u32)i << 14);
    /* blocks written since they were placed, and unchanged since the last picture */
    for (pltt = 0; pltt < 2 && sBlocksUnnamed; pltt++) {
        for (i = 0; i < BLOCKS; i++) {
            VramBlock *b = &sBlock[pltt][i];
            u32 sig = 0, g;
            if (!b->len || b->name) continue;
            unnamed++;
            g = range_gen(pltt ? map_texpal : map_tex, 0, b->addr, b->len, &sig);
            if (g <= b->gen) continue;
            if (g != b->seen) {
                b->seen = g;
                continue;
            }
            b->name = block_name(pltt, b);
            if (b->name) block_known(pltt, b);
        }
    }
    if (!unnamed) sBlocksUnnamed = 0;
    for (i = 0; i < TEX_CACHE && sAwaited; i++) {
        TexEntry *t = &sTexCache[i];
        int fmt = (int)((t->param >> 26) & 7);
        u32 addr = (t->param & 0xFFFF) << 3, tlen, plen, sig, g, g2 = 0, sum;
        if (!t->tex || !t->awaited) continue;
        tex_ranges(fmt, addr, t->pltt, t->w, t->h, &tlen, &plen);
        sig = sig_seed();
        g = range_gen(map_tex, 0, addr, tlen, &sig);
        if (fmt == 5) g2 = range_gen(map_tex, 0, 0x20000, 0x20000, &sig);
        if (g2 > g) g = g2;
        if (plen) g2 = range_gen(map_texpal, 0, t->pltt, plen, &sig);
        if (g2 > g) g = g2;
        if (t->gen && t->sig == sig && g <= t->gen) { /* already up to date */
            t->awaited = FALSE;
            continue;
        }
        left = TRUE;
        if (spent >= AHEAD_BUDGET) continue; /* left for the next picture */
        if (!range_mapped(map_tex, addr, tlen) || (plen && fmt != 5 && !range_mapped(map_texpal, t->pltt, plen))) continue;
        sum = tex_sum(fmt, addr, t->pltt, tlen, plen);
        if (t->gen && sum == t->sum) {
            t->gen = sGen;
            t->sig = sig;
            t->awaited = FALSE;
            continue;
        }
        spent += (u32)(t->w * t->h);
        made++;
        if (t->gen && t->used + 3 > sRender) tex_fresh(t); /* a picture may still show the old one */
        tex_convert(t, fmt, addr, t->pltt, t->param);
        t->gen = sGen;
        t->sig = sig;
        t->sum = sum;
        t->checked = 0;
        t->awaited = FALSE;
    }
    sAwaited = left;
    if (made) {
        gPvrTotals.texAhead += made;
        if (log < 0) log = getenv("RH_TEXLOG") != NULL;
        if (log) printf("[rhdc] textures: %u made ahead, %u texels; %u known, %u drawn from no block\n", (unsigned)made, (unsigned)spent, (unsigned)sLearnedCount, (unsigned)sLearnedNot);
    }
}

/* Frees cached textures not used in the last frames, when texture memory runs out. */
static void tex_free_old(void) {
    int i;
    for (i = 0; i < TEX_CACHE; i++) {
        TexEntry *t = &sTexCache[i];
        if (t->tex && t->used + 2 < sRender) {
            pvr_mem_free(t->tex);
            memset(t, 0, sizeof *t);
        }
    }
    for (i = 0; i < OBJ_CACHE; i++) {
        ObjTex *t = &sObjCache[i];
        if (t->tex && t->used + 2 < sFrame) {
            pvr_mem_free(t->tex);
            memset(t, 0, sizeof *t);
        }
    }
}

/* ==================================================================== */
/* 3D lists                                                             */
/* ==================================================================== */

#define R3_POLYS 2048
#define R3_VTX 8192
#define R3_HDRS 256

enum { L_OP, L_PT, L_TR, L_COUNT };
static const int kPvrList[L_COUNT] = { PVR_LIST_OP_POLY, PVR_LIST_PT_POLY, PVR_LIST_TR_POLY };

/* A vertex as gpu3d.c writes it (hw.h). x and y are in the list's pixels, which Rec3d.sc,
 * ox and oy convert to DS pixels. z is 1/w; times Rec3d.kz it is in units of the layer's
 * depth base. */
typedef HwVtx V3;

typedef struct P3 {
    float x0, y0, x1, y1; /* bounding box, DS pixels */
    u16 hdr;
    u8 list, nv; /* list also holds P3_UNDER, the number of the record's folded quads over the polygon */
    u32 v0;
} P3;
#define P3_UNDER(list) ((list) >> 6)
#define P3_LIST 0x3F
#define R3_DIMS 3

typedef struct HdrKey {
    pvr_ptr_t tex;
    u32 fmt;
    u16 w, h;
    u8 list, clamp, flip, dwrite;
} HdrKey;

/* One converted 3D list. Each slot (Hw3dList.slot, the layers of dual 3D) keeps two, the
 * one being shown and the next. In dual 3D the other layer's list comes back unchanged
 * every other frame. */
typedef struct Rec3d {
    pvr_poly_hdr_t hdr[R3_HDRS];
    HdrKey key[R3_HDRS];
    TexEntry *tex[R3_HDRS]; /* kept in the cache for as long as the list is shown */
    P3 poly[R3_POLYS];
    V3 *vtx; /* the geometry engine's array of this list (sVtxPool) */
    int nhdr, npoly, nvtx;
    int lfirst[L_COUNT], lcount[L_COUNT]; /* poly[] grouped by PowerVR list, in order within each */
    float sc, ox, oy; /* list pixels to DS pixels: x * sc + ox */
    float kz;         /* z to depth: the nearest w, or 1 for orthographic lists, whose z is set */
    /* Folded quads: whole-screen translucent quads (the dark layer behind a message) are mixed into
     * the colors of the polygons under them, not drawn. Alphas (1 to 30) and colors, in drawing
     * order; a polygon is under the last P3_UNDER(list) of them. */
    int ndim;
    u8 dim[R3_DIMS];
    u32 dimColor[R3_DIMS];
} Rec3d;

/* What a frame's 3D draws: the clear color and its lists in order. */
typedef struct Frame3d {
    int nlist;
    s8 slot[2], buf[2];
    float zbase[2];
    u32 tv;
    BOOL clear;       /* draw the clear color (its alpha is not 0) */
    u32 clearColor;   /* BGR555 */
    int clearAlpha;   /* 1-31 */
} Frame3d;

static Rec3d sRec[2][2] __attribute__((aligned(32))); /* [slot][buffer] */
/* Vertices are not copied. A record takes the list's array from the geometry engine and
 * gives back the one it had (hw.h, Hw3dList.spare). These four are the initial stock. */
#ifndef GPU3D_VTX_MAX
#error "GPU3D_VTX_MAX: the size of the geometry engine's vertex arrays (the Makefile's DEFINES)"
#endif
static V3 sVtxPool[2][2][GPU3D_VTX_MAX] __attribute__((aligned(32)));
static int sRecLast[2] = { -1, -1 };                 /* the buffer each slot filled last */
static Frame3d sF3[2];
static int sF3Shown = -1, sF3Ready = -1;
static BOOL sF3Fresh; /* a list of the coming frame is new, not kept */
static u32 sF3FreshSlots; /* which of them, one bit per slot */
/* The coming frame is the first of a dual 3D pair. Only its lower list (slot 0, the world
 * of an event on both DS screens) is new; the upper one, from the same turn of the game's
 * loop, comes with the next frame (PvrGpu_Present). */
static BOOL sF3Half;

/* The depth bands (1/w) of a frame's list 0 and of dual 3D's list 1 over it. A list's
 * depths run from its base / Z3_RANGE to its base x Z3_NEAR (list_depth). */
#define Z3_BASE0 (1.0f / 32768.0f)
#define Z3_BASE1 (1.0f / 4.0f)
#define Z3_RANGE 4095.0f
#define Z3_NEAR 1.9f /* list 0 has to stay under list 1, and that under the 2D in front (z_2d) */
/* An orthographic list's depths run from the base to the base / (1 + Z3_ORTHO). */
#define Z3_ORTHO 2.0f
#define Z3_CLEAR (1.5f / 268435456.0f) /* behind all 3D, in front of the 2D under it */

/* Header lookup by open addressing over the key's four words. HdrKey has no padding. */
#define HDR_HASH 512 /* power of two, above R3_HDRS */
static s16 sHdrHash[HDR_HASH];

/* Compiled headers by key, kept from one picture to the next. A scene only uses a few
 * dozen. */
#define HDR_KEEP 256 /* power of two */
static HdrKey sHdrKeepKey[HDR_KEEP];
static pvr_poly_hdr_t sHdrKeep[HDR_KEEP] __attribute__((aligned(32)));
static u8 sHdrKeepOk[HDR_KEEP];

static int hdr_get(Rec3d *r, const HdrKey *k, TexEntry *t) {
    const u32 *w = (const u32 *)k;
    u32 h = ((w[0] * 0x9E3779B1u) ^ (w[1] * 0x85EBCA77u) ^ (w[2] * 0xC2B2AE3Du) ^ (w[3] * 0x27D4EB2Fu)) >> 23;
    pvr_poly_cxt_t cxt;
    const u32 g = h & (HDR_KEEP - 1);
    const u32 *kk = (const u32 *)&sHdrKeepKey[g];
    int i;
    for (;; h = (h + 1) & (HDR_HASH - 1)) {
        const u32 *e;
        i = sHdrHash[h];
        if (i < 0) break;
        e = (const u32 *)&r->key[i];
        if (e[0] == w[0] && e[1] == w[1] && e[2] == w[2] && e[3] == w[3]) return i;
    }
    if (r->nhdr >= R3_HDRS) return -1;
    i = r->nhdr++;
    sHdrHash[h] = (s16)i;
    r->key[i] = *k;
    r->tex[i] = t;
    if (sHdrKeepOk[g] && kk[0] == w[0] && kk[1] == w[1] && kk[2] == w[2] && kk[3] == w[3]) {
        r->hdr[i] = sHdrKeep[g];
        return i;
    }
    if (k->tex) {
        pvr_poly_cxt_txr(&cxt, kPvrList[k->list], (int)k->fmt, k->w, k->h, k->tex,
                         world_linear() && world_texture(k->clamp) ? PVR_FILTER_BILINEAR : PVR_FILTER_NONE);
        cxt.txr.uv_clamp = k->clamp;
        cxt.txr.uv_flip = k->flip;
        cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
        cxt.txr.alpha = k->list == L_OP ? PVR_TXRALPHA_DISABLE : PVR_TXRALPHA_ENABLE;
    } else {
        pvr_poly_cxt_col(&cxt, kPvrList[k->list]);
    }
    cxt.gen.alpha = k->list == L_OP ? PVR_ALPHA_DISABLE : PVR_ALPHA_ENABLE;
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.gen.specular = PVR_SPECULAR_ENABLE;
    cxt.depth.comparison = PVR_DEPTHCMP_GREATER;
    cxt.depth.write = k->dwrite ? PVR_DEPTHWRITE_ENABLE : PVR_DEPTHWRITE_DISABLE;
    if (k->list != L_OP) { /* punch-through included, see hdr_send */
        cxt.blend.src = PVR_BLEND_SRCALPHA;
        cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
    } else {
        cxt.blend.src = PVR_BLEND_ONE;
        cxt.blend.dst = PVR_BLEND_ZERO;
    }
    pvr_poly_compile(&r->hdr[i], &cxt);
    sHdrKeepKey[g] = *k;
    sHdrKeep[g] = r->hdr[i];
    sHdrKeepOk[g] = 1;
    return i;
}

/* Applies the world's filter setting to headers already compiled: those of the records,
 * which are reused when a list is kept, and the kept ones. */
static void hdr_filter(pvr_poly_hdr_t *hdr, const HdrKey *k) {
    u32 *w = (u32 *)hdr;
    if (!k->tex || !world_texture(k->clamp)) return;
    w[2] = sWorldLinear ? (w[2] | sFilterBits) : (w[2] & ~sFilterBits);
}

BOOL PvrGpu_ToggleFilter(void) {
    int s, b, i;
    sWorldLinear = !world_linear();
    for (s = 0; s < 2; s++)
        for (b = 0; b < 2; b++)
            for (i = 0; i < sRec[s][b].nhdr; i++) hdr_filter(&sRec[s][b].hdr[i], &sRec[s][b].key[i]);
    for (i = 0; i < HDR_KEEP; i++)
        if (sHdrKeepOk[i]) hdr_filter(&sHdrKeep[i], &sHdrKeepKey[i]);
    return sWorldLinear;
}

static const HwPoly *sSortPoly;

static int poly_cmp(const void *pa, const void *pb) {
    int ia = *(const int *)pa, ib = *(const int *)pb;
    const HwPoly *a = &sSortPoly[ia], *b = &sSortPoly[ib];
    if (a->ymax != b->ymax) return a->ymax - b->ymax;
    if (a->ymin != b->ymin) return a->ymin - b->ymin;
    return ia - ib;
}

static u8 sCol6[64], sAlpha5[32]; /* 6-bit color and 5-bit alpha to 8 bits */

/*
 * Sets the PowerVR depth (1/w) of r's vertices: r->vtx[].z, times r->kz.
 *
 * The DS compares z-buffer depths, and one list can mix a perspective world with orthographic
 * text. The world keeps its own 1/w, which is linear in depth: 1/w = (depth - A) / B. Everything
 * else goes where the world would be at its depth. Depths nearer than the world share the band from
 * 1 to Z3_NEAR. Fully orthographic lists are spread over Z3_ORTHO.
 */

/* A console rounds each triangle's depth on its own, so small ones flicker if the layers are too close.
 * The game's layers are 16 depths apart. spread() maps a depth to 0..1 counting only the units of
 * SPREAD_W depths in use, which gives every layer the same gap. */
#define SPREAD_N 8192
#define SPREAD_W (32768.0f / SPREAD_N)
static u32 sSpreadUsed[SPREAD_N / 32];
static u16 sSpreadAt[SPREAD_N / 32]; /* units used before each word */
static float sSpreadK;               /* 1 / units used */
static inline int bits32(u32 v) {
    v -= (v >> 1) & 0x55555555u;
    v = (v & 0x33333333u) + ((v >> 2) & 0x33333333u);
    v = (v + (v >> 4)) & 0x0F0F0F0Fu;
    v += v >> 8;
    return (int)((v + (v >> 16)) & 63);
}
static inline int spread_unit(float d) {
    return d <= 0.0f ? 0 : d >= 32767.0f ? SPREAD_N - 1 : (int)(d * (1.0f / SPREAD_W));
}
RT_LATE static void spread_use(float d0, float d1) {
    int i = spread_unit(d0), e = spread_unit(d1);
    for (; i <= e; i++) sSpreadUsed[i >> 5] |= 1u << (i & 31);
}
static void spread_sum(void) {
    int i, n = 0;
    for (i = 0; i < SPREAD_N / 32; i++) {
        sSpreadAt[i] = (u16)n;
        if (sSpreadUsed[i]) n += bits32(sSpreadUsed[i]);
    }
    sSpreadK = n ? 1.0f / (float)n : 0.0f;
}
RT_LATE static float spread(float d) {
    int i = spread_unit(d);
    u32 w = sSpreadUsed[i >> 5], bit = 1u << (i & 31);
    float n = (float)(sSpreadAt[i >> 5] + bits32(w & (bit - 1)));
    if (w & bit) n += d * (1.0f / SPREAD_W) - (float)i;
    return n * sSpreadK;
}

/* Overlapping polygons at the same depth flicker on a console. On the DS the first one drawn wins, so
 * each goes a step behind those it overlaps that are drawn before it. */
#define TIE_N 1024
#define TIE_SLOTS 256     /* power of two */
#define TIE_STEP SPREAD_W /* smaller in a tall stack */
#define TIE_ROOM 15.0f    /* stays in front of the next layer */
typedef struct Tie {
    int x0, y0, x1, y1; /* eighths of a pixel */
    float d;
    u32 order;
    struct Tie *next;
    u16 v0;
    u8 nv, rank;
} Tie;
static Tie sTie[TIE_N] __attribute__((aligned(32))); /* flat polygons: one depth */
static u16 sTilt[2048];                              /* the others */
static int sTieN, sTiltN;

/* Larger is drawn later: opaque polygons by bottom and top row, then the translucent ones. */
static inline u32 tie_order(const HwPoly *p, BOOL manual) {
    const int fmt = (int)((p->tex >> 26) & 7);
    const u32 y = (u32)(p->ymax + 1024) << 11 | (u32)(p->ymin + 1024);
    if (((p->attr >> 16) & 31) == 31 && fmt != 1 && fmt != 6) return y;
    return 1u << 22 | (manual ? 0 : y);
}

/* Moves the polygons of a chain apart. t: the last drawn, and next the one before it. */
static void tie_chain(Tie *t, float end) {
    static Tie *seq[TIE_N];
    Tie *const last = t;
    float step = TIE_STEP, used = -1.0f;
    int n = 0, top = 0;
    for (; t; t = t->next) seq[n++] = t;
    while (n-- > 0) {
        const Tie *q;
        const int x0 = (t = seq[n])->x0, y0 = t->y0, x1 = t->x1, y1 = t->y1;
        const u32 above = (t->order & 2047) << 11; /* opaque ones from here on end above it */
        int rank = 0;
        for (q = t->next; q && q->order >= above; q = q->next)
            if (q->rank >= rank && q->x0 < x1 && x0 < q->x1 && q->y0 < y1 && y0 < q->y1 && q->d == t->d)
                rank = q->rank + 1;
        t->rank = (u8)(rank < 255 ? rank : 255);
        if (rank > top) top = rank;
    }
    if ((float)top * TIE_STEP > TIE_ROOM) step = TIE_ROOM / (float)top;
    for (t = last; t; t = t->next) {
        t->d += (float)t->rank * step;
        if (t->d < end && t->d != used) {
            used = t->d;
            spread_use(used, used);
        }
    }
}

/* Fills sTie and sTilt with the polygons outside the world, and marks the depths they use. */
RT_LATE static void depth_ties(const Rec3d *r, const Hw3dList *l, int main, float end) {
    static Tie *last[TIE_SLOTS]; /* chains by depth */
    const BOOL manual = (l->swapParam & 1) != 0;
    int i, k, n = 0, nt = 0;
    memset(last, 0, sizeof last);
    memset(sSpreadUsed, 0, sizeof sSpreadUsed);
    for (i = 0; i < l->npoly; i++) {
        const HwPoly *p = &l->poly[i];
        const V3 *v = &r->vtx[p->v0];
        float d0, d1;
        BOOL same = TRUE; /* one 1/w */
        Tie *t;
        if (p->cls == main || p->nv < 3 || p->nv > 16 || p->v0 + p->nv > r->nvtx) continue;
        d0 = d1 = v[0].d;
        for (k = 1; k < p->nv; k++) {
            const float d = v[k].d;
            if (d < d0) d0 = d;
            if (d > d1) d1 = d;
            if (v[k].z != v[0].z) same = FALSE;
        }
        if (d0 != d1 || !same || n == TIE_N) { /* use all it covers, or its texture would bend */
            if (d0 < end) spread_use(d0, d1 < end ? d1 : end);
            sTilt[nt++] = (u16)i;
            continue;
        }
        t = &sTie[n++];
        t->x0 = (int)(p->x0 * 8.0f);
        t->y0 = (int)(p->y0 * 8.0f);
        t->x1 = (int)(p->x1 * 8.0f);
        t->y1 = (int)(p->y1 * 8.0f);
        t->d = d0;
        t->order = tie_order(p, manual);
        t->v0 = (u16)p->v0;
        t->nv = p->nv;
    }
    sTieN = n;
    sTiltN = nt;
    for (i = 0; i < n; i++) {
        Tie *t = &sTie[i], **at = &last[(*(const u32 *)&t->d * 0x9E3779B1u) >> 24];
        while (*at && (*at)->order > t->order) at = &(*at)->next;
        t->next = *at;
        *at = t;
    }
    for (i = 0; i < TIE_SLOTS; i++)
        if (last[i]) tie_chain(last[i], end);
    spread_sum();
}

static void list_depth(Rec3d *r, const Hw3dList *l) {
    int cnt[HW_DEPTH_CLASSES] = {0}, i, k, main = -1;
    float A, kzB, kz, ikz, d0, ld = -1.0f, ls = 0.0f; /* ls: spread(ld) */
    for (i = 0; i < l->npoly; i++)
        if (l->poly[i].cls < l->ncls) cnt[l->poly[i].cls]++;
    for (i = 0; i < l->ncls && i < HW_DEPTH_CLASSES; i++)
        if (l->depB[i] < 0.0f && cnt[i] && (main < 0 || cnt[i] > cnt[main])) main = i;
    if (main < 0) {
        depth_ties(r, l, main, 32768.0f);
        r->kz = 1.0f;
        for (i = 0; i < sTieN; i++) {
            const Tie *t = &sTie[i];
            if (t->d != ld) ls = 1.0f / (1.0f + spread(ld = t->d) * Z3_ORTHO);
            for (k = 0; k < t->nv; k++) r->vtx[t->v0 + k].z = ls;
        }
        for (i = 0; i < sTiltN; i++) {
            const HwPoly *p = &l->poly[sTilt[i]];
            V3 *v = &r->vtx[p->v0];
            for (k = 0; k < p->nv; k++) v[k].z = 1.0f / (1.0f + spread(v[k].d) * Z3_ORTHO);
        }
        return;
    }
    kz = l->wmin; /* 1 / (w / wmin) */
    ikz = 1.0f / kz;
    r->kz = kz;
    A = l->depA[main];
    kzB = kz / l->depB[main];
    d0 = A + l->depB[main] * ikz; /* the depth where the line reaches 1 */
    depth_ties(r, l, main, d0);
    for (i = 0; i < sTieN; i++) {
        const Tie *t = &sTie[i];
        const float d = t->d;
        float g = (d - A) * kzB;
        if (d < d0) {
            if (d != ld) ls = spread(ld = d);
            g = 1.0f + (1.0f - ls) * (Z3_NEAR - 1.0f);
        }
        if (g < 1.0f / Z3_RANGE) g = 1.0f / Z3_RANGE;
        g *= ikz;
        for (k = 0; k < t->nv; k++) r->vtx[t->v0 + k].z = g;
    }
    for (i = 0; i < sTiltN; i++) {
        const HwPoly *p = &l->poly[sTilt[i]];
        const int n = p->nv;
        V3 *v = &r->vtx[p->v0];
        float g[16], gmin = 1e30f, gmax = 0.0f, gsum = 0.0f, qmin = 1e30f, qmax = 0.0f, csum = 0.0f;
        for (k = 0; k < n; k++) {
            float d = v[k].d, q = v[k].z, gk = (d - A) * kzB;
            if (d < d0) {
                if (d != ld) ls = spread(ld = d);
                gk = 1.0f + (1.0f - ls) * (Z3_NEAR - 1.0f);
            }
            if (gk < 1.0f / Z3_RANGE) gk = 1.0f / Z3_RANGE;
            g[k] = gk;
            gsum += gk;
            csum += gk / q;
            if (gk < gmin) gmin = gk;
            if (gk > gmax) gmax = gk;
            if (q < qmin) qmin = q;
            if (q > qmax) qmax = q;
        }
        if (qmax <= qmin * 1.0001f) {
            float flat = gmax > gmin * 1.03f ? gsum / (float)n * ikz : 0.0f;
            for (k = 0; k < n; k++) v[k].z = flat != 0.0f ? flat : g[k] * ikz;
        } else {
            float c = csum / (float)n * ikz;
            for (k = 0; k < n; k++) {
                float z = c * v[k].z;
                v[k].z = z > Z3_NEAR * ikz ? Z3_NEAR * ikz : z;
            }
        }
    }
}

/*
 * What a quad shows of a texture with clear texels: 0 nothing, 1 part, 2 only opaque texels (can go
 * in the opaque list), 3 part, and the quad was cut down to it. Saves fill. Only for plain
 * rectangles: no repeat or mirroring, and no cutting if tilted.
 */
static int quad_cover(const TexEntry *t, V3 *v) {
    float u0 = v[0].u, u1 = u0, v0 = v[0].v, v1 = v0, gx = (float)(t->w >> t->bs), gy = (float)(t->h >> t->bs);
    float nu0, nu1, nv0, nv1, xa = 0, xb = 0, ya = 0, yb = 0;
    int k, bx0, bx1, by0, by1, y, ry0 = -1, ry1 = 0, cx0, cx1;
    u32 need, cols = 0;
    BOOL full = TRUE, ha = FALSE, hb = FALSE, va = FALSE, vb = FALSE;
    for (k = 1; k < 4; k++) {
        if (v[k].u < u0) u0 = v[k].u;
        if (v[k].u > u1) u1 = v[k].u;
        if (v[k].v < v0) v0 = v[k].v;
        if (v[k].v > v1) v1 = v[k].v;
    }
    if (u0 < -0.0001f || v0 < -0.0001f || u1 > 1.0001f || v1 > 1.0001f || u1 - u0 < 0.0001f || v1 - v0 < 0.0001f) return 1;
    for (k = 0; k < 4; k++)
        if ((v[k].u != u0 && v[k].u != u1) || (v[k].v != v0 && v[k].v != v1)) return 1;
    bx0 = (int)(u0 * gx + 0.01f);
    bx1 = (int)(u1 * gx + 0.99f);
    by0 = (int)(v0 * gy + 0.01f);
    by1 = (int)(v1 * gy + 0.99f);
    if (bx0 < 0) bx0 = 0;
    if (by0 < 0) by0 = 0;
    if (bx1 > (int)gx) bx1 = (int)gx;
    if (by1 > (int)gy) by1 = (int)gy;
    if (bx1 <= bx0 || by1 <= by0) return 1;
    need = (bx1 - bx0 >= 32 ? 0xFFFFFFFFu : (1u << (bx1 - bx0)) - 1) << bx0;
    for (y = by0; y < by1; y++) {
        u32 m = t->some[y] & need;
        if (m) {
            cols |= m;
            if (ry0 < 0) ry0 = y;
            ry1 = y + 1;
        }
        if ((t->full[y] & need) != need) full = FALSE;
    }
    if (!cols) return 0;
    if (full) return 2;
    for (cx0 = bx0; !(cols >> cx0 & 1); cx0++) {}
    for (cx1 = bx1; !(cols >> (cx1 - 1) & 1); cx1--) {}
    nu0 = (float)cx0 / gx;
    nu1 = (float)cx1 / gx;
    nv0 = (float)ry0 / gy;
    nv1 = (float)ry1 / gy;
    if (nu0 < u0) nu0 = u0;
    if (nu1 > u1) nu1 = u1;
    if (nv0 < v0) nv0 = v0;
    if (nv1 > v1) nv1 = v1;
    if (nu0 == u0 && nu1 == u1 && nv0 == v0 && nv1 == v1) return 1;
    /* u runs along x and v along y: find x at u0 and u1, y at v0 and v1 */
    for (k = 0; k < 4; k++) {
        if (v[k].z != v[0].z) return 1;
        if (v[k].u == u0) {
            if (ha && v[k].x != xa) return 1;
            xa = v[k].x;
            ha = TRUE;
        } else {
            if (hb && v[k].x != xb) return 1;
            xb = v[k].x;
            hb = TRUE;
        }
        if (v[k].v == v0) {
            if (va && v[k].y != ya) return 1;
            ya = v[k].y;
            va = TRUE;
        } else {
            if (vb && v[k].y != yb) return 1;
            yb = v[k].y;
            vb = TRUE;
        }
    }
    if (!ha || !hb || !va || !vb) return 1;
    for (k = 0; k < 4; k++) {
        BOOL lo = v[k].u == u0, top = v[k].v == v0;
        v[k].x = xa + (xb - xa) * ((lo ? nu0 : nu1) - u0) / (u1 - u0);
        v[k].u = lo ? nu0 : nu1;
        v[k].y = ya + (yb - ya) * ((top ? nv0 : nv1) - v0) / (v1 - v0);
        v[k].v = top ? nv0 : nv1;
    }
    return 3;
}

static void add_list(Rec3d *r, const Hw3dList *l, u32 disp, int scale) {
    static int order[2048];
    /* For each drawn polygon in list order: its index in l->poly, its header and its list. */
    static u16 from[R3_POLYS], hdrOf[R3_POLYS];
    static u8 listOf[R3_POLYS], blendOf[R3_POLYS];
    int i, j, n = 0, nT = 0, at[L_COUNT] = {0};
    int quad[R3_DIMS], nquad = 0; /* the whole-screen quads to fold, as indices into the record */
    float fullW = l->tv ? (float)(HW_TV_W * scale) : (float)SCR_W, fullH = l->tv ? (float)(HW_TV_H * scale) : (float)SCR_H;
    /* The last polygon's texture, palette, opacity and depth-write bit, and the header and
     * list they gave. Runs of polygons share them. */
    u32 lastTex = 0, lastPltt = 0;
    int lastSel = -1, lastH = 0, lastList = 0;
    float sc = l->tv ? 1.0f / (float)scale : 1.0f;
    float ox = l->tv ? -(float)HW_TV_ORIGIN_X : 0.0f, oy = l->tv ? -(float)HW_TV_ORIGIN_Y : 0.0f;

    r->sc = sc;
    r->ox = ox;
    r->oy = oy;
    r->ndim = 0;

    /* r->vtx is the list's own array (hw_ext_render3d), and the depths are written into it */
    r->nvtx = l->nvtx < GPU3D_VTX_MAX ? l->nvtx : GPU3D_VTX_MAX;
    list_depth(r, l);

    /* opaque polygons in list order, then translucent ones (sorted unless manual) */
    for (i = 0; i < l->npoly && n < 2048; i++) {
        const HwPoly *p = &l->poly[i];
        int a = (int)((p->attr >> 16) & 31), fmt = (int)((p->tex >> 26) & 7);
        if (!(a != 31 || fmt == 1 || fmt == 6)) order[n++] = i;
    }
    for (i = 0; i < l->npoly && n + nT < 2048; i++) {
        const HwPoly *p = &l->poly[i];
        int a = (int)((p->attr >> 16) & 31), fmt = (int)((p->tex >> 26) & 7);
        if (a != 31 || fmt == 1 || fmt == 6) order[n + nT++] = i;
    }
    if (!(l->swapParam & 1) && nT > 1) {
        sSortPoly = l->poly;
        qsort(order + n, (size_t)nT, sizeof(int), poly_cmp);
    }
    n += nT;

    for (i = 0; i < n; i++) {
        const HwPoly *p = &l->poly[order[i]];
        int a = (int)((p->attr >> 16) & 31), mode = (int)((p->attr >> 4) & 3);
        int fmt = (int)((p->tex >> 26) & 7);
        BOOL textured = (disp & 1) && fmt != 0;
        TexEntry *t = NULL;
        HdrKey k;
        int h, sel = (a != 31) | (int)((p->attr >> 10) & 2);

        if (a == 0 || mode == 3 || p->nv < 3) continue; /* wireframe and shadow polygons are not drawn */
        if (r->npoly >= R3_POLYS) break;
        if (p->v0 + p->nv > r->nvtx) continue;
        blendOf[r->npoly] = (u8)((a != 31 || fmt == 1 || fmt == 6) | (((p->attr >> 11) & 1) << 1));
        if (nquad < R3_DIMS && a != 31 && !textured && mode == 0 && !(p->attr & (1u << 11)) && p->nv == 4 &&
            p->x0 <= 0.0f && p->y0 <= 0.0f && p->x1 >= fullW && p->y1 >= fullH && fill_trim()) {
            const V3 *v = &r->vtx[p->v0];
            int k;
            for (k = 0; k < 4; k++)
                if (v[k].z != v[0].z || ((v[k].argb ^ v[0].argb) & 0xFFFFFFu) || (v[k].x != p->x0 && v[k].x != p->x1) ||
                    (v[k].y != p->y0 && v[k].y != p->y1))
                    break;
            if (k == 4) quad[nquad++] = r->npoly;
        }
        /* a quad of a texture with clear texels that does not repeat: what does it show */
        if (textured && p->nv == 4 && !((p->tex >> 16) & 3) && fill_trim()) {
            t = tex_get(p->tex, p->pltt);
            if (t && (t->transparent || t->soft)) {
                int c = quad_cover(t, &r->vtx[p->v0]);
                if (c == 0) continue;
                if (c == 2 && a == 31 && !t->soft) sel |= 4;
                if (c == 3) blendOf[r->npoly] |= 4;
            }
        }
        if (sel == lastSel && p->tex == lastTex && p->pltt == lastPltt) {
            from[r->npoly] = (u16)order[i];
            hdrOf[r->npoly] = (u16)lastH;
            listOf[r->npoly++] = (u8)lastList;
            at[lastList]++;
            continue;
        }
        if (textured && !t) t = tex_get(p->tex, p->pltt);
        if (a != 31 || (t && t->soft)) k.list = L_TR;
        else if (t && t->transparent && !(sel & 4)) k.list = L_PT;
        else k.list = L_OP;
        k.dwrite = k.list != L_TR || (p->attr & (1u << 11)) != 0;
        if (t) {
            k.tex = t->tex;
            k.fmt = t->fmt;
            k.w = (u16)t->w;
            k.h = (u16)t->h;
            k.clamp = (u8)((((p->tex >> 16) & 1) ? 0 : PVR_UVCLAMP_U) | (((p->tex >> 17) & 1) ? 0 : PVR_UVCLAMP_V));
            k.flip = (u8)((((p->tex >> 16) & (p->tex >> 18) & 1) ? PVR_UVFLIP_U : 0) |
                          (((p->tex >> 17) & (p->tex >> 19) & 1) ? PVR_UVFLIP_V : 0));
        } else {
            k.tex = 0;
            k.fmt = 0;
            k.w = k.h = 0;
            k.clamp = k.flip = 0;
        }
        h = hdr_get(r, &k, t);
        if (h < 0) break;
        lastSel = sel;
        lastTex = p->tex;
        lastPltt = p->pltt;
        lastH = h;
        lastList = k.list;
        from[r->npoly] = (u16)order[i];
        hdrOf[r->npoly] = (u16)h;
        listOf[r->npoly++] = k.list;
        at[k.list]++;
    }

    /*
     * Work out what each whole-screen quad covers: opaque polygons behind it and translucent ones
     * drawn before it. If one is partly in front, or under this quad but not a later one, draw the
     * quads normally.
     */
    while (nquad > 0 && quad[nquad - 1] >= r->npoly) nquad--;
    if (nquad > 0) {
        int q;
        for (i = 0; i < r->npoly; i++) {
            const HwPoly *p = &l->poly[from[i]];
            const V3 *v = &r->vtx[p->v0];
            float lo = v[0].z, hi = lo;
            int k, level = 0;
            for (k = 1; k < p->nv; k++) {
                if (v[k].z < lo) lo = v[k].z;
                if (v[k].z > hi) hi = v[k].z;
            }
            for (q = nquad - 1; q >= 0; q--) {
                float zq = r->vtx[l->poly[from[quad[q]]].v0].z;
                if (i == quad[q]) break;
                if (blendOf[i] & 1) {
                    if (i > quad[q] || ((blendOf[i] & 2) && lo >= zq)) continue;
                    if ((blendOf[i] & 2) && hi >= zq) break;
                } else {
                    if (lo >= zq) continue;
                    if (hi >= zq) break;
                }
                if (level != nquad - 1 - q) break; /* under this one, not under a later one */
                level++;
            }
            if (q >= 0 && i != quad[q]) break;
            listOf[i] = (u8)((listOf[i] & P3_LIST) | (level << 6));
        }
        if (i == r->npoly) {
            for (q = 0; q < nquad; q++) {
                const HwPoly *p = &l->poly[from[quad[q]]];
                r->dim[q] = (u8)((p->attr >> 16) & 31);
                r->dimColor[q] = r->vtx[p->v0].argb & 0xFFFFFFu;
                listOf[quad[q]] = 0xFF; /* not drawn */
                at[L_TR]--;
            }
            r->ndim = nquad;
        } else {
            for (i = 0; i < r->npoly; i++) listOf[i] &= P3_LIST;
            nquad = 0;
        }
    }

    /* Group by list, keeping the order within each. at[] holds the counts, then the next
     * positions. */
    for (i = 0, j = 0; i < L_COUNT; i++) {
        r->lfirst[i] = j;
        r->lcount[i] = at[i];
        j += at[i];
        at[i] = r->lfirst[i];
    }
    for (i = 0; i < r->npoly; i++) {
        const HwPoly *p = &l->poly[from[i]];
        P3 *q;
        if (listOf[i] == 0xFF) continue;
        q = &r->poly[at[listOf[i] & P3_LIST]++];
        q->hdr = hdrOf[i];
        q->list = listOf[i]; /* includes how many quads it is under */
        q->nv = p->nv;
        q->v0 = (u32)p->v0;
        q->x0 = p->x0 * sc + ox;
        q->y0 = p->y0 * sc + oy;
        q->x1 = p->x1 * sc + ox;
        q->y1 = p->y1 * sc + oy;
        if (blendOf[i] & 4) { /* cut by quad_cover: recompute its box from the corners */
            const V3 *v = &r->vtx[p->v0];
            float x0 = v[0].x, x1 = x0, y0 = v[0].y, y1 = y0;
            int k;
            for (k = 1; k < 4; k++) {
                if (v[k].x < x0) x0 = v[k].x;
                if (v[k].x > x1) x1 = v[k].x;
                if (v[k].y < y0) y0 = v[k].y;
                if (v[k].y > y1) y1 = v[k].y;
            }
            q->x0 = x0 * sc + ox;
            q->y0 = y0 * sc + oy;
            q->x1 = x1 * sc + ox;
            q->y1 = y1 * sc + oy;
        }
    }
    r->npoly -= nquad;
}

/*
 * The folded quads' effect on a color under them: color * k + c. Counts the last `under` quads of
 * list li and all quads of the lists over it; li -1 is under everything. FALSE if none.
 */
static BOOL dim_of(int li, int under, float *k, float c[3]) {
    const Frame3d *r = &sF3[sF3Shown];
    BOOL any = FALSE;
    int j;
    *k = 1.0f;
    c[0] = c[1] = c[2] = 0.0f;
    if (sF3Shown < 0) return FALSE;
    for (j = li < 0 ? 0 : li; j < r->nlist; j++) {
        const Rec3d *rl = &sRec[r->slot[j]][r->buf[j]];
        int q;
        for (q = j == li ? rl->ndim - under : 0; q < rl->ndim; q++) {
            float a = (float)rl->dim[q] / 31.0f, t = 1.0f - a;
            *k *= t;
            c[0] = c[0] * t + (float)((rl->dimColor[q] >> 16) & 255) / 255.0f * a;
            c[1] = c[1] * t + (float)((rl->dimColor[q] >> 8) & 255) / 255.0f * a;
            c[2] = c[2] * t + (float)(rl->dimColor[q] & 255) / 255.0f * a;
            any = TRUE;
        }
    }
    return any;
}


/* Brings the frame's textures up to date within the budget. Returns FALSE if some are left.
 * Used only for frames with one list, because a dual 3D list is handed over once and kept. */
static BOOL tex_ready(const Hw3dFrame *f) {
    const Hw3dList *l = &f->list[0];
    static int log = -1; /* RH_TEXLOG=1: log hand-overs with over 10,000 texels to convert */
    int i, pass;
    sTexSpent = 0;
    sTexOver = FALSE;
    if (f->nlist != 1 || l->kept || !(f->disp3dcnt & 1) || sTexHeld >= TEX_HOLD_MAX) return TRUE;
    /* first count; then convert, within the budget if it is a load or the rest of one */
    for (pass = 0; pass < 2; pass++) {
        sTexCount = pass == 0;
        sTexLimit = pass == 1;
        sTexNeed = 0;
        for (i = 0; i < l->npoly && !sTexOver; i++) {
            const HwPoly *p = &l->poly[i];
            if (((p->attr >> 16) & 31) == 0 || ((p->attr >> 4) & 3) == 3 || p->nv < 3 || !((p->tex >> 26) & 7)) continue;
            tex_get(p->tex, p->pltt);
        }
        sTexCount = sTexLimit = FALSE;
        if (pass == 0) {
            if (log < 0) log = getenv("RH_TEXLOG") != NULL;
            if (log && sTexNeed > 10000) printf("[rhdc] textures: %u texels to convert, %d held\n", (unsigned)sTexNeed, sTexHeld);
            if (sTexNeed <= TEX_LOAD && !sTexHeld) return TRUE;
        }
    }
    return !sTexOver;
}

/* TRUE while the picture waits for textures that the last hand-overs left. */
static BOOL tex_holding(void) { return sTexHeld > 0 && sTexHeld < TEX_HOLD_MAX; }

/* TRUE if the last list was not taken. It is then handed over again at the next V-blank
 * that has no newer one; the game waits meanwhile (TV_PORT_TEX_WAIT). */
BOOL hw_ext_render3d_again(void) { return tex_holding(); }
void rt_tv_tex_wait(int on);

void hw_ext_render3d(Hw3dFrame *f) {
    int fb = sF3Shown == 0 ? 1 : 0, i, j;
    Frame3d *F = &sF3[fb];
    const Frame3d *S = sF3Shown >= 0 ? &sF3[sF3Shown] : NULL;
    u32 cc = f->rregs[RR_CLEAR_COLOR >> 2];
    u64 t0 = timer_ns_gettime64();
    u32 tex0 = sStat.tex3d, texels0 = sStat.texels3d;

    scan_dirty();
    sRender++;
    tex_retired_free();
    for (i = 0; i < 32; i++) sTexPage[i] = vram_tex_ptr((u32)i << 14);
    for (i = 0; i < 6; i++) sPalPage[i] = vram_texpal_ptr((u32)i << 14);

    /* Textures are left: do not take this list, and keep showing the last picture. */
    if (!tex_ready(f)) {
        sTexHeld++;
        gPvrTotals.texHeld++;
        rt_tv_tex_wait(tex_holding());
        goto done;
    }
    sTexHeld = 0;
    rt_tv_tex_wait(FALSE);

    F->nlist = 0;
    F->tv = f->list[f->nlist - 1].tv;
    F->clearColor = cc & 0x7FFF;
    F->clearAlpha = (int)((cc >> 16) & 31);
    F->clear = F->clearAlpha != 0;
    for (i = 0; i < f->nlist; i++) {
        Hw3dList *l = &f->list[i];
        int slot = l->slot & 1, b;
        Rec3d *r;
        if (l->kept) {
            b = sRecLast[slot];
            if (b < 0) continue;
            r = &sRec[slot][b];
            for (j = 0; j < r->nhdr; j++)
                if (r->tex[j] && r->tex[j]->tex == r->key[j].tex) r->tex[j]->used = sRender;
        } else {
            int shown = -1;
            if (S)
                for (j = 0; j < S->nlist; j++)
                    if (S->slot[j] == slot) shown = S->buf[j];
            b = shown == 0 ? 1 : 0;
            r = &sRec[slot][b];
            l->spare = r->vtx ? r->vtx : sVtxPool[slot][b];
            r->vtx = (V3 *)l->vtx;
            r->nhdr = r->npoly = r->nvtx = 0;
            memset(sHdrHash, 0xFF, sizeof sHdrHash);
            add_list(r, l, f->disp3dcnt, f->scale);
            sRecLast[slot] = b;
            sF3Fresh = TRUE;
            sF3FreshSlots |= 1u << slot;
            sStat.lists3d++;
            sStat.polys3d += (u32)r->npoly;
            gPvrTotals.polys3d += (u32)r->npoly;
            sStat.vtx3d += (u32)r->nvtx;
        }
        F->slot[F->nlist] = (s8)slot;
        F->buf[F->nlist] = (s8)b;
        F->zbase[F->nlist] = (f->nlist == 2 && i == 1) ? Z3_BASE1 : Z3_BASE0;
        F->nlist++;
    }
    /* A kept list uses the textures as they are now, as on the DS, which renders it again
     * from VRAM. Its headers are updated if a texture has moved (tex_fresh). */
    for (i = 0; i < F->nlist; i++) {
        Rec3d *r = &sRec[F->slot[i]][F->buf[i]];
        for (j = 0; j < r->nhdr; j++) {
            TexEntry *t = r->tex[j];
            if (t && t->prev && r->key[j].tex == t->prev && t->tex) {
                r->key[j].tex = t->tex;
                r->hdr[j].mode3 = (r->hdr[j].mode3 & ~0x001FFFFFu) | (((u32)(uintptr_t)t->tex & 0x00FFFFF8u) >> 3);
            }
        }
    }
    sF3Ready = fb;
done:
    t0 = timer_ns_gettime64() - t0;
    if (t0 > 20000000)
        printf("[rhdc] 3d hand-over %u ms: %u textures, %u texels\n", (unsigned)(t0 / 1000000), (unsigned)(sStat.tex3d - tex0),
               (unsigned)(sStat.texels3d - texels0));
    sStat.ns3d += t0;
    gPvrTotals.ns3d += t0;
}

/* ==================================================================== */
/* The 2D frame                                                         */
/* ==================================================================== */

/* The frame being shown, from hw_ext_frame2d's last call. It stays valid until the next
 * (hw.h). */
static const Hw2dFrame sFNone;
static const Hw2dFrame *sFp = &sFNone;
#define sF (*sFp)
static BOOL sHaveFrame;
static ObjTex *sObjTex[2][128];

static int bg_kind(int e, u32 dispcnt, int bg) {
    int mode = (int)(dispcnt & 7);
    switch (bg) {
    case 0: return (e == 0 && (dispcnt & DC_BG0_3D)) ? BGK_3D : BGK_TEXT;
    case 1: return mode == 6 ? BGK_NONE : BGK_TEXT;
    case 2:
        switch (mode) {
        case 0: case 1: case 3: return BGK_TEXT;
        case 2: case 4: return BGK_AFFINE;
        case 5: return BGK_EXT;
        case 6: return e == 0 ? BGK_LARGE : BGK_NONE;
        default: return BGK_NONE;
        }
    default:
        switch (mode) {
        case 0: return BGK_TEXT;
        case 1: case 2: return BGK_AFFINE;
        case 3: case 4: case 5: return BGK_EXT;
        default: return BGK_NONE;
        }
    }
}

/* TRUE for a direct color bitmap: an extended BG with bits 7 and 2 of BGCNT set. */
static BOOL bg_is_bmp16(u32 cnt) {
    return (cnt & 0x84) == 0x84;
}

static void stat_frame(void) {
    if (sStat.on < 0) {
        sStat.on = getenv("RH_TRACE") != NULL;
        sStatDump = sStat.on && atoi(getenv("RH_TRACE")) >= 2;
    }
    if (!sStat.on || sFrame % 30) return;
    printf("pvr: per frame: 2d %.2f ms (%u bg scans, %u tiles, %u bitmap rows, %u objs), 3d %.2f ms (%u lists, %u polys, %u vertices, %u textures, %u texels); "
           "VRAM pages written %u, changed %u; present %.2f ms + wait %.2f ms; texture memory free %lu KB; "
           "%lu KB over heap; filled (screens) opaque %.2f punch-through %.2f translucent %.2f\n", /* heap: its end to the top of RAM */
           sStat.ns2d / 30e6, sStat.bgScans / 30, sStat.tiles / 30, sStat.bmpRows / 30, sStat.objs / 30, sStat.ns3d / 30e6,
           sStat.lists3d, sStat.polys3d / 30, sStat.vtx3d / 30, sStat.tex3d / 30, sStat.texels3d / 30, sPagesWritten / 30, sPagesChanged / 30, sStat.nsPresent / 30e6, sStat.nsWait / 30e6,
           (unsigned long)(pvr_mem_available() / 1024), (unsigned long)((0x8D000000u - (u32)(uintptr_t)sbrk(0)) / 1024),
           (double)(sStat.area[L_OP] / (30.0f * (float)(vid_mode->width * vid_mode->height))),
           (double)(sStat.area[L_PT] / (30.0f * (float)(vid_mode->width * vid_mode->height))),
           (double)(sStat.area[L_TR] / (30.0f * (float)(vid_mode->width * vid_mode->height))));
    memset(&sStat.tiles, 0, sizeof sStat - offsetof(typeof(sStat), tiles));
    sPagesWritten = sPagesChanged = 0;
}

void hw_ext_frame2d(const Hw2dFrame *f) {
    int e, b, bg, i;
    u64 t0 = timer_ns_gettime64(), t1;
    u32 was[5] = { sStat.tiles, sStat.bgScans, sStat.bmpRows, sStat.objs, sPagesChanged };
    scan_dirty();
    t1 = timer_ns_gettime64();
    sFrame++;
    sFp = f;
    sHaveFrame = TRUE;
    {
        /* for frame_same, hashed here while the palettes and the OAM are in the cache */
        u32 h[2] = { 0x811C9DC5u ^ (u32)sF.nband[0] ^ ((u32)sF.nband[1] << 8) ^ sF.powcnt1, 0x9747B28Cu ^ sF.tv };
        words_hash(sF.band[0], (u32)sF.nband[0] * sizeof sF.band[0][0], h);
        words_hash(sF.band[1], (u32)sF.nband[1] * sizeof sF.band[1][0], h);
        words_hash(sF.palette, sizeof sF.palette, h);
        words_hash(sF.oam, sizeof sF.oam, h);
        sFHash[0] = h[0];
        sFHash[1] = h[1];
    }
    if (sF3Ready >= 0) {
        /* the 3D has changed unless every list was kept and the rest is as before */
        const Frame3d *N = &sF3[sF3Ready], *O = sF3Shown >= 0 ? &sF3[sF3Shown] : NULL;
        int j;
        BOOL diff = sF3Fresh || !O || N->nlist != O->nlist || N->tv != O->tv || N->clearColor != O->clearColor ||
                    N->clearAlpha != O->clearAlpha || N->clear != O->clear;
        for (j = 0; !diff && j < N->nlist; j++)
            diff = N->slot[j] != O->slot[j] || N->buf[j] != O->buf[j] || N->zbase[j] != O->zbase[j];
        if (diff) s3dSerial++;
        sF3Half = N->nlist == 2 && sF3FreshSlots == 1;
        sF3Fresh = FALSE;
        sF3FreshSlots = 0;
        sF3Shown = sF3Ready;
        sF3Ready = -1;
    }
    for (e = 0; e < 2; e++) {
        u32 objOn = 0, dispcnt0 = sF.band[e][0].reg[0];
        /* A tv frame shows only the layers the tv code asked for (view_engines); skip the
         * textures of the others. Frames without such a request show both DS screens in
         * full. */
        u32 shown = sF.tv ? HW_TV_LAYERS(sF.tv, e) : 0x1Fu;
        for (b = 0; b < sF.nband[e]; b++) {
            const u32 *reg = sF.band[e][b].reg;
            u32 dispcnt = reg[0];
            if (shown & 0x10) objOn |= dispcnt & DC_OBJ_ON;
            for (bg = 0; bg < 4; bg++) {
                u32 cnt = Reg16(reg, R_BGCNT(bg));
                int k;
                if (!(dispcnt & (0x100u << bg)) || !(shown & (1u << bg))) continue;
                k = bg_kind(e, dispcnt, bg);
                if (k == BGK_TEXT) bg_text_update(e, bg, cnt, dispcnt);
                else if (k == BGK_EXT && bg_is_bmp16(cnt)) bg_bmp_update(e, bg, cnt);
            }
        }
        for (i = 0; i < 128; i++) {
            const u8 *o = sF.oam + e * 0x400 + i * 8;
            u32 a0 = Rd16(o), a1 = Rd16(o + 2), a2 = Rd16(o + 4);
            int mode = (int)((a0 >> 10) & 3);
            sObjTex[e][i] = NULL;
            if (!objOn) continue;
            if (!(a0 & 0x100) && (a0 & 0x200)) continue;
            if ((a0 >> 14) == 3 || mode == 2 || (mode == 3 && !(a2 >> 12))) continue;
            sObjTex[e][i] = obj_tex(e, dispcnt0, a0, a1, a2);
        }
    }
    t1 -= t0;
    t0 = timer_ns_gettime64() - t0;
    /* log an unusually long hand-over */
    if (t0 > 20000000)
        printf("[rhdc] 2d hand-over %u ms (pages %u ms, %u changed): tiles %u of %u layers, bitmap rows %u, objs %u\n",
               (unsigned)(t0 / 1000000), (unsigned)(t1 / 1000000), (unsigned)(sPagesChanged - was[4]),
               (unsigned)(sStat.tiles - was[0]), (unsigned)(sStat.bgScans - was[1]), (unsigned)(sStat.bmpRows - was[2]),
               (unsigned)(sStat.objs - was[3]));
    sStat.ns2d += t0;
    gPvrTotals.ns2d += t0;
    stat_frame();
}

/* ==================================================================== */
/* Drawing                                                              */
/* ==================================================================== */

/* A vertex while clipping: DS position, depth, texture coordinates in texels, color. */
typedef struct CV {
    float x, y, z, u, v, r, g, b, a;
} CV;
#define CV_FIELDS 9
#define CV_MAX 16

typedef struct View {
    float ox, oy, sx, sy; /* output = o + DS position * s */
} View;

typedef struct Rect {
    float x0, y0, x1, y1; /* DS pixels */
} Rect;

/* Keeps the part of polygon in[n] where field k is >= bound (ge) or <= bound. */
static int clip_plane(const CV *in, int n, CV *out, int k, float bound, BOOL ge) {
    int i, m = 0;
    for (i = 0; i < n && m < CV_MAX - 1; i++) {
        const float *p = (const float *)&in[i], *q = (const float *)&in[(i + 1) % n];
        float dp = ge ? p[k] - bound : bound - p[k];
        float dq = ge ? q[k] - bound : bound - q[k];
        if (dp >= 0.0f) out[m++] = in[i];
        if ((dp >= 0.0f) != (dq >= 0.0f)) {
            float t = dp / (dp - dq), *o = (float *)&out[m++];
            int j;
            for (j = 0; j < CV_FIELDS; j++) o[j] = p[j] + (q[j] - p[j]) * t;
            o[k] = bound;
        }
    }
    return m;
}

/* Clips the polygon in a[n] to r, using b as scratch. Returns the count, with the result in
 * a. */
static int clip_rect(CV *a, CV *b, int n, const Rect *r) {
    n = clip_plane(a, n, b, 0, r->x0, TRUE);
    n = clip_plane(b, n, a, 0, r->x1, FALSE);
    n = clip_plane(a, n, b, 1, r->y0, TRUE);
    n = clip_plane(b, n, a, 1, r->y1, FALSE);
    return n;
}

static u32 pack_color(float r, float g, float b, float a) {
    int ir = (int)(r * 255.0f + 0.5f), ig = (int)(g * 255.0f + 0.5f), ib = (int)(b * 255.0f + 0.5f);
    int ia = (int)(a * 255.0f + 0.5f);
    ir = ir < 0 ? 0 : ir > 255 ? 255 : ir;
    ig = ig < 0 ? 0 : ig > 255 ? 255 : ig;
    ib = ib < 0 ? 0 : ib > 255 ? 255 : ib;
    ia = ia < 0 ? 0 : ia > 255 ? 255 : ia;
    return ((u32)ia << 24) | ((u32)ir << 16) | ((u32)ig << 8) | (u32)ib;
}

/* Sends convex polygon v[n] as a strip, with u and v scaled by su and sv. */
static void emit(const View *vw, const CV *v, int n, float su, float sv, u32 oargb) {
    pvr_vertex_t pv;
    int k, lo = 1, hi = n - 1;
    if (n < 3) return;
    if (sStat.on > 0) {
        float x0 = v[0].x, x1 = x0, y0 = v[0].y, y1 = y0;
        for (k = 1; k < n; k++) {
            if (v[k].x < x0) x0 = v[k].x;
            if (v[k].x > x1) x1 = v[k].x;
            if (v[k].y < y0) y0 = v[k].y;
            if (v[k].y > y1) y1 = v[k].y;
        }
        sStat.area[sStatList] += (x1 - x0) * (y1 - y0) * vw->sx * vw->sy;
        if (sStatDump && sFrame % 300 < 2 && (x1 - x0) * (y1 - y0) * vw->sx * vw->sy > 3000.0f)
            printf("pvr: big 2d list %d (%d,%d)-(%d,%d)\n", sStatList, (int)x0, (int)y0, (int)x1, (int)y1);
    }
    for (k = 0; k < n; k++) {
        const CV *c = &v[k == 0 ? 0 : (k & 1) ? lo++ : hi--];
        pv.flags = k == n - 1 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        pv.x = vw->ox + c->x * vw->sx;
        pv.y = vw->oy + c->y * vw->sy;
        pv.z = c->z;
        pv.u = c->u * su;
        pv.v = c->v * sv;
        pv.argb = pack_color(c->r, c->g, c->b, c->a);
        pv.oargb = oargb;
        pvr_prim(&pv, sizeof pv);
    }
}

/* A layer's color: texel * mul + off. Translucent layers are drawn with `alpha`. */
typedef struct Fx {
    float mul, off, alpha;
    BOOL tr;
} Fx;

static int min16(int v) {
    return v > 16 ? 16 : v;
}

/* layer is 0-3 for a BG, LAYER_OBJ or LAYER_BD. objMode is 1 for a semi-transparent OBJ, 3
 * for a bitmap OBJ with alpha. The 3D layer blends by its polygons' alpha, and is only
 * brightened or darkened where no 2nd target is under it. */
static void layer_fx(const u32 *reg, int layer, int objMode, int objAlpha, BOOL is3d, Fx *fx) {
    u32 bldcnt = Reg16(reg, R_BLDCNT), bldalpha = Reg16(reg, R_BLDALPHA), mb = Reg16(reg, R_MASTERBRIGHT);
    int effect = (int)((bldcnt >> 6) & 3), eva = min16((int)(bldalpha & 31)), evb = min16((int)((bldalpha >> 8) & 31));
    int evy = min16((int)(Reg16(reg, R_BLDY) & 31)), mbMode = (int)((mb >> 14) & 3), mbf = min16((int)(mb & 31));
    BOOL second = ((bldcnt >> 8) & 0x3F & ~(1u << layer)) != 0;
    fx->mul = 1.0f;
    fx->off = 0.0f;
    fx->alpha = 1.0f;
    fx->tr = FALSE;
    if (layer == LAYER_OBJ && objMode == 1 && second) {
        fx->tr = TRUE;
    } else if (layer == LAYER_OBJ && objMode == 3 && objAlpha < 15 && second) {
        fx->tr = TRUE;
        eva = objAlpha + 1;
        evb = 15 - objAlpha;
    } else if ((bldcnt & (1u << layer)) && !(is3d && second)) {
        if (effect == 1 && second) fx->tr = TRUE;
        else if (effect == 2) {
            fx->mul = 1.0f - evy / 16.0f;
            fx->off = evy / 16.0f;
        } else if (effect == 3) {
            fx->mul = 1.0f - evy / 16.0f;
        }
    }
    if (mbf && (mbMode == 1 || mbMode == 2)) {
        float k = 1.0f - mbf / 16.0f;
        fx->mul *= k;
        fx->off = fx->off * k + (mbMode == 1 ? mbf / 16.0f : 0.0f);
    }
    if (fx->tr) {
        fx->mul *= eva / 16.0f;
        fx->off *= eva / 16.0f;
        fx->alpha = 1.0f - evb / 16.0f;
    }
}

static u32 gray(float v) {
    return pack_color(v, v, v, 0.0f);
}

/* The depth of a 2D layer of rank r (back to front). r3d is the 3D's rank in this view. */
#define RANK_ENGINE (21 * 256)
#define RANK_SPAN 16384.0f
static float z_2d(int r, int r3d) {
    return r < r3d ? (1.0f / 536870912.0f) * (1.0f + r / RANK_SPAN) : 0.5f * (1.0f + r / RANK_SPAN);
}

/* A layer's slot within its engine: 0 for the backdrop, then BG3..BG0 and the OBJs for each
 * priority from 3 to 0. */
static int slot_of(int prio, int layer) {
    return 1 + (3 - prio) * 5 + (layer == LAYER_OBJ ? 4 : 3 - layer);
}

static void hdr_send(pvr_poly_cxt_t *cxt, int list, BOOL blendAdd) {
    pvr_poly_hdr_t h;
    sStatList = list;
    cxt->gen.culling = PVR_CULLING_NONE;
    cxt->gen.specular = PVR_SPECULAR_ENABLE;
    cxt->gen.alpha = list == L_OP ? PVR_ALPHA_DISABLE : PVR_ALPHA_ENABLE;
    cxt->depth.comparison = PVR_DEPTHCMP_GEQUAL;
    cxt->depth.write = PVR_DEPTHWRITE_ENABLE;
    if (cxt->txr.enable == PVR_TEXTURE_ENABLE) {
        cxt->txr.env = PVR_TXRENV_MODULATEALPHA;
        cxt->txr.alpha = list == L_OP ? PVR_TXRALPHA_DISABLE : PVR_TXRALPHA_ENABLE;
    }
    /* Punch-through has to blend by alpha. With ONE/ZERO a console paints failed texels black;
     * Flycast doesn't. */
    if (list == L_TR && blendAdd) {
        cxt->blend.src = PVR_BLEND_ONE;
        cxt->blend.dst = PVR_BLEND_INVSRCALPHA;
    } else if (list != L_OP) {
        cxt->blend.src = PVR_BLEND_SRCALPHA;
        cxt->blend.dst = PVR_BLEND_INVSRCALPHA;
    } else {
        cxt->blend.src = PVR_BLEND_ONE;
        cxt->blend.dst = PVR_BLEND_ZERO;
    }
    pvr_poly_compile(&h, cxt);
    pvr_prim(&h, sizeof h);
}

/* Set while drawing a layer under the 3D when the 3D has folded quads (dim_of), which then
 * apply to the layer's colors too. */
static BOOL sUnder3d;
static float sUnderK, sUnderC[3];

/* A flat quad over r (DS pixels). */
static void flat_quad(const View *vw, int list, const Rect *r, float z, float cr, float cg, float cb, float ca) {
    pvr_poly_cxt_t cxt;
    CV a[4];
    int i;
    if (sUnder3d) {
        cr = cr * sUnderK + sUnderC[0];
        cg = cg * sUnderK + sUnderC[1];
        cb = cb * sUnderK + sUnderC[2];
    }
    pvr_poly_cxt_col(&cxt, kPvrList[list]);
    hdr_send(&cxt, list, FALSE);
    for (i = 0; i < 4; i++) {
        a[i].x = (i == 1 || i == 2) ? r->x1 : r->x0;
        a[i].y = i >= 2 ? r->y1 : r->y0;
        a[i].z = z;
        a[i].u = a[i].v = 0.0f;
        a[i].r = cr;
        a[i].g = cg;
        a[i].b = cb;
        a[i].a = ca;
    }
    emit(vw, a, 4, 1.0f, 1.0f, 0);
}

/* Draws a textured polygon, already set up in a[n] in texel coordinates, clipped to clip. */
static void tex_poly(const View *vw, int list, CV *a, int n, const Rect *clip, pvr_poly_cxt_t *cxt, const Fx *fx,
                     float texW, float texH) {
    CV b[CV_MAX];
    int i;
    n = clip_rect(a, b, n, clip);
    if (n < 3) return;
    for (i = 0; i < n; i++) {
        a[i].r = a[i].g = a[i].b = sUnder3d ? fx->mul * sUnderK : fx->mul;
        a[i].a = fx->alpha;
    }
    hdr_send(cxt, list, fx->tr);
    emit(vw, a, n, 1.0f / texW, 1.0f / texH,
         sUnder3d ? pack_color(fx->off * sUnderK + sUnderC[0], fx->off * sUnderK + sUnderC[1],
                               fx->off * sUnderK + sUnderC[2], 0.0f)
                  : gray(fx->off));
}

static void quad_cv(CV *a, float x0, float y0, float x1, float y1, float z) {
    int i;
    for (i = 0; i < 4; i++) {
        a[i].x = (i == 1 || i == 2) ? x1 : x0;
        a[i].y = i >= 2 ? y1 : y0;
        a[i].z = z;
    }
}

/* What a view draws of one engine. */
typedef struct EngineDraw {
    int e;
    int order;  /* 0: drawn first, with its backdrop; 1: over it */
    int layers; /* BG0-3, OBJ bits */
    Rect clip;  /* DS pixels */
    BOOL tv;    /* rows above and below the DS screen use the nearest band's registers */
} EngineDraw;

static BOOL engine_powered(int e) {
    return (sF.powcnt1 & 1) && (sF.powcnt1 & (e == 0 ? 0x0002u : 0x0200u));
}

/* The rows of band b of an engine, clipped. */
static BOOL band_rect(const EngineDraw *d, int b, Rect *r) {
    const HwBand *band = &sF.band[d->e][b];
    r->x0 = d->clip.x0;
    r->x1 = d->clip.x1;
    r->y0 = (float)band->y0;
    r->y1 = (float)band->y1;
    if (d->tv && band->y0 == 0) r->y0 = -(float)HW_TV_ORIGIN_Y;
    if (d->tv && band->y1 == SCR_H) r->y1 = (float)(SCR_H + HW_TV_ORIGIN_Y);
    if (r->y0 < d->clip.y0) r->y0 = d->clip.y0;
    if (r->y1 > d->clip.y1) r->y1 = d->clip.y1;
    return r->y1 > r->y0 && r->x1 > r->x0;
}

/* TRUE if no tile in columns x0..x1-1, rows y0..y1-1 has a clear pixel. */
static BOOL bg_full(const BgTex *t, int x0, int y0, int x1, int y1) {
    u64 need = (x1 - x0 >= 64 ? ~0ull : (1ull << (x1 - x0)) - 1) << x0;
    int y;
    for (y = y0; y < y1; y++)
        if ((t->full[y] & need) != need) return FALSE;
    return TRUE;
}

static int floor_div(float a, int b) {
    int q = (int)(a / (float)b);
    return (float)(q * b) > a ? q - 1 : q;
}

/*
 * Draws the non-empty part of a text BG, one quad per repeat of the map. Uses the opaque list if
 * nothing in it is clear.
 */
static void draw_text_bg(const View *vw, int list, const EngineDraw *d, int b, int bg, float z) {
    const HwBand *band = &sF.band[d->e][b];
    const BgTex *t = &sBg[d->e][bg];
    pvr_poly_cxt_t cxt;
    Rect r;
    Fx fx;
    float hofs, vofs;
    int i, kx, ky, kx0, kx1, ky0, ky1;
    if (!t->tex || !band_rect(d, b, &r)) return;
    if (t->x1 <= t->x0 && fill_trim()) return;
    layer_fx(band->reg, bg, 0, 0, FALSE, &fx);
    if (fx.tr ? list != L_TR : list == L_TR) return;
    hofs = (float)(Reg16(band->reg, R_BGHOFS(bg)) & 0x1FF);
    vofs = (float)(Reg16(band->reg, R_BGVOFS(bg)) & 0x1FF);
    kx0 = floor_div(r.x0 + hofs, t->w);
    kx1 = floor_div(r.x1 + hofs, t->w);
    ky0 = floor_div(r.y0 + vofs, t->h);
    ky1 = floor_div(r.y1 + vofs, t->h);
    for (ky = ky0; ky <= ky1; ky++) {
        for (kx = kx0; kx <= kx1; kx++) {
            /* where this repetition is on the screen, and which of its tiles are drawn */
            float ox = (float)(kx * t->w) - hofs, oy = (float)(ky * t->h) - vofs;
            CV a[CV_MAX];
            Rect q;
            int tx0, ty0, tx1, ty1, to;
            q.x0 = ox + (float)(t->x0 * 8);
            q.x1 = ox + (float)(t->x1 * 8);
            q.y0 = oy + (float)(t->y0 * 8);
            q.y1 = oy + (float)(t->y1 * 8);
            if (!fill_trim()) {
                q.x0 = ox;
                q.x1 = ox + (float)t->w;
                q.y0 = oy;
                q.y1 = oy + (float)t->h;
            }
            if (q.x0 < r.x0) q.x0 = r.x0;
            if (q.x1 > r.x1) q.x1 = r.x1;
            if (q.y0 < r.y0) q.y0 = r.y0;
            if (q.y1 > r.y1) q.y1 = r.y1;
            if (q.x1 <= q.x0 || q.y1 <= q.y0) continue;
            to = L_TR;
            if (!fx.tr) {
                tx0 = (int)((q.x0 - ox) / 8.0f);
                ty0 = (int)((q.y0 - oy) / 8.0f);
                tx1 = (int)((q.x1 - ox + 7.999f) / 8.0f);
                ty1 = (int)((q.y1 - oy + 7.999f) / 8.0f);
                if (tx1 > t->w / 8) tx1 = t->w / 8;
                if (ty1 > t->h / 8) ty1 = t->h / 8;
                to = fill_trim() && bg_full(t, tx0, ty0, tx1, ty1) ? L_OP : L_PT;
            }
            if (to != list) continue;
            quad_cv(a, q.x0, q.y0, q.x1, q.y1, z);
            for (i = 0; i < 4; i++) {
                a[i].u = a[i].x + hofs;
                a[i].v = a[i].y + vofs;
            }
            pvr_poly_cxt_txr(&cxt, kPvrList[list],
                             PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(d->e * 2) | PVR_TXRFMT_TWIDDLED, t->w, t->h, t->tex,
                             PVR_FILTER_NONE);
            tex_poly(vw, list, a, 4, &q, &cxt, &fx, (float)t->w, (float)t->h);
        }
    }
}

static void draw_bmp_bg_whole(const View *vw, int list, const EngineDraw *d, int b, int bg, float z) {
    const HwBand *band = &sF.band[d->e][b];
    const BmpTex *t = &sBmp[d->e][bg];
    u32 cnt = Reg16(band->reg, R_BGCNT(bg));
    int ai = bg - 2, i, n = 4;
    float pa = (float)(s16)Reg16(band->reg, R_BGPA(ai)) / 256.0f, pb = (float)(s16)Reg16(band->reg, R_BGPB(ai)) / 256.0f;
    float pc = (float)(s16)Reg16(band->reg, R_BGPC(ai)) / 256.0f, pd = (float)(s16)Reg16(band->reg, R_BGPD(ai)) / 256.0f;
    float rx = (float)band->refX[ai] / 256.0f, ry = (float)band->refY[ai] / 256.0f;
    pvr_poly_cxt_t cxt;
    CV a[CV_MAX], tmp[CV_MAX];
    Rect r;
    Fx fx;
    if (!t->tex || !band_rect(d, b, &r)) return;
    layer_fx(band->reg, bg, 0, 0, FALSE, &fx);
    if ((fx.tr ? L_TR : L_PT) != list) return;
    quad_cv(a, r.x0, r.y0, r.x1, r.y1, z);
    for (i = 0; i < 4; i++) {
        float dy = a[i].y - (float)band->y0;
        a[i].u = rx + pa * a[i].x + pb * dy;
        a[i].v = ry + pc * a[i].x + pd * dy;
    }
    if (!(cnt & 0x2000)) {
        n = clip_plane(a, n, tmp, 3, 0.0f, TRUE);
        n = clip_plane(tmp, n, a, 3, (float)t->w, FALSE);
        n = clip_plane(a, n, tmp, 4, 0.0f, TRUE);
        n = clip_plane(tmp, n, a, 4, (float)t->h, FALSE);
    }
    pvr_poly_cxt_txr(&cxt, kPvrList[list], PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_NONTWIDDLED, t->w, t->h, t->tex,
                     PVR_FILTER_NONE);
    tex_poly(vw, list, a, n, &r, &cxt, &fx, (float)t->w, (float)t->h);
}

static void draw_bmp_bg(const View *vw, int list, const EngineDraw *d, int b, int bg, float z) {
    const HwBand *band = &sF.band[d->e][b];
    const BmpTex *t = &sBmp[d->e][bg];
    u32 cnt = Reg16(band->reg, R_BGCNT(bg));
    int ai = bg - 2, i, n = 4;
    float pa = (float)(s16)Reg16(band->reg, R_BGPA(ai)) / 256.0f, pb = (float)(s16)Reg16(band->reg, R_BGPB(ai)) / 256.0f;
    float pc = (float)(s16)Reg16(band->reg, R_BGPC(ai)) / 256.0f, pd = (float)(s16)Reg16(band->reg, R_BGPD(ai)) / 256.0f;
    float rx = (float)band->refX[ai] / 256.0f, ry = (float)band->refY[ai] / 256.0f;
    pvr_poly_cxt_t cxt;
    CV a[CV_MAX], tmp[CV_MAX];
    Rect r;
    Fx fx;
    BOOL wrap = (cnt & 0x2000) != 0, whole;
    if (!t->tex || !band_rect(d, b, &r)) return;
    if (!fill_trim()) {
        draw_bmp_bg_whole(vw, list, d, b, bg, z);
        return;
    }
    if (t->x1 <= t->x0) return; /* empty */
    /* as for the text BGs: only the area that is not clear, and opaque if it has no clear
     * pixel */
    whole = t->x0 == 0 && t->y0 == 0 && t->x1 == t->w && t->y1 == t->h;
    layer_fx(band->reg, bg, 0, 0, FALSE, &fx);
    if ((fx.tr ? L_TR : t->solid && (whole || !wrap) ? L_OP : L_PT) != list) return;
    quad_cv(a, r.x0, r.y0, r.x1, r.y1, z);
    for (i = 0; i < 4; i++) {
        float dy = a[i].y - (float)band->y0;
        a[i].u = rx + pa * a[i].x + pb * dy;
        a[i].v = ry + pc * a[i].x + pd * dy;
    }
    if (!wrap) {
        /* no wrap: only the bitmap itself */
        n = clip_plane(a, n, tmp, 3, (float)t->x0, TRUE);
        n = clip_plane(tmp, n, a, 3, (float)t->x1, FALSE);
        n = clip_plane(a, n, tmp, 4, (float)t->y0, TRUE);
        n = clip_plane(tmp, n, a, 4, (float)t->y1, FALSE);
    }
    pvr_poly_cxt_txr(&cxt, kPvrList[list], PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_NONTWIDDLED, t->w, t->h, t->tex,
                     PVR_FILTER_NONE);
    tex_poly(vw, list, a, n, &r, &cxt, &fx, (float)t->w, (float)t->h);
}

/* The parts of windows 0 and 1 that hide OBJs, for port/tv/battle_hud.c. A range that wraps gives
 * two. One that touches the DS screen's edge continues past it, as in gpu2d.c's BuildWindow. */
#define OBJ_CUTS 8
static int win_range(u32 r, int size, float *lo, float *hi) {
    int a = (int)(r >> 8), b = (int)(r & 0xFF), n = 0, i;
    if (a <= b) {
        if (a < b) { lo[n] = (float)a; hi[n++] = (float)b; }
    } else {
        lo[n] = (float)a; hi[n++] = (float)size;
        if (b > 0) { lo[n] = 0.0f; hi[n++] = (float)b; }
    }
    for (i = 0; i < n; i++) {
        if (lo[i] <= 0.0f) lo[i] = -1.0e6f;
        if (hi[i] >= (float)size) hi[i] = 1.0e6f;
    }
    return n;
}

static int obj_cuts(const u32 *reg, Rect *cut) {
    u32 dispcnt = reg[0];
    int n = 0, w, i, j;
    if (!(dispcnt & 0x6000) || !(Reg16(reg, R_WINOUT) & 0x10)) return 0;
    for (w = 0; w < 2; w++) {
        float x0[2], x1[2], y0[2], y1[2];
        int nx, ny;
        if (!(dispcnt & (0x2000u << w)) || ((Reg16(reg, R_WININ) >> (8 * w)) & 0x10)) continue;
        nx = win_range(Reg16(reg, R_WINH(w)), SCR_W, x0, x1);
        ny = win_range(Reg16(reg, R_WINV(w)), SCR_H, y0, y1);
        for (i = 0; i < nx; i++) {
            for (j = 0; j < ny && n < OBJ_CUTS; j++) {
                cut[n].x0 = x0[i]; cut[n].x1 = x1[i];
                cut[n].y0 = y0[j]; cut[n].y1 = y1[j];
                n++;
            }
        }
    }
    return n;
}

/* Like tex_poly, for the parts of the polygon outside the rectangles: beside each one it
 * crosses, then above and below. */
static void tex_poly_cut(const View *vw, int list, CV *a, int n, const Rect *clip, pvr_poly_cxt_t *cxt, const Fx *fx,
                         float texW, float texH, const Rect *cut, int nc) {
    CV p[CV_MAX], q[CV_MAX], t[CV_MAX];
    const Rect *c;
    float lox, hix, loy, hiy;
    int i, m, k;
    for (;; nc--) {
        if (nc == 0) {
            tex_poly(vw, list, a, n, clip, cxt, fx, texW, texH);
            return;
        }
        c = &cut[nc - 1];
        lox = hix = a[0].x;
        loy = hiy = a[0].y;
        for (i = 1; i < n; i++) {
            if (a[i].x < lox) lox = a[i].x;
            if (a[i].x > hix) hix = a[i].x;
            if (a[i].y < loy) loy = a[i].y;
            if (a[i].y > hiy) hiy = a[i].y;
        }
        if (lox < c->x1 && hix > c->x0 && loy < c->y1 && hiy > c->y0) break;
    }
    m = clip_plane(a, n, p, 0, c->x0, FALSE);
    if (m >= 3) tex_poly_cut(vw, list, p, m, clip, cxt, fx, texW, texH, cut, nc - 1);
    m = clip_plane(a, n, p, 0, c->x1, TRUE);
    if (m >= 3) tex_poly_cut(vw, list, p, m, clip, cxt, fx, texW, texH, cut, nc - 1);
    m = clip_plane(a, n, t, 0, c->x0, TRUE);
    m = clip_plane(t, m, q, 0, c->x1, FALSE);
    k = clip_plane(q, m, p, 1, c->y0, FALSE);
    if (k >= 3) tex_poly_cut(vw, list, p, k, clip, cxt, fx, texW, texH, cut, nc - 1);
    k = clip_plane(q, m, p, 1, c->y1, TRUE);
    if (k >= 3) tex_poly_cut(vw, list, p, k, clip, cxt, fx, texW, texH, cut, nc - 1);
}

static void draw_objs(const View *vw, int list, const EngineDraw *d, int prio, int rank, int r3d) {
    const u32 *reg = sF.band[d->e][0].reg;
    const u8 *oam = sF.oam + d->e * 0x400;
    Rect cut[OBJ_CUTS];
    int ncut = obj_cuts(reg, cut);
    int i;
    for (i = 127; i >= 0; i--) {
        const ObjTex *t = sObjTex[d->e][i];
        const u8 *o = oam + i * 8;
        u32 a0 = Rd16(o), a1 = Rd16(o + 2), a2 = Rd16(o + 4);
        int mode = (int)((a0 >> 10) & 3), affine = (a0 & 0x100) != 0;
        int ow, oh, bw, bh, wx, wy;
        float z;
        pvr_poly_cxt_t cxt;
        Fx fx;
        if (!t || (int)((a2 >> 10) & 3) != prio) continue;
        layer_fx(reg, LAYER_OBJ, mode, (int)(a2 >> 12), FALSE, &fx);
        if ((fx.tr ? L_TR : L_PT) != list) continue;
        ow = t->w;
        oh = t->h;
        bw = ow;
        bh = oh;
        if (affine && (a0 & 0x200)) {
            bw <<= 1;
            bh <<= 1;
        }
        z = z_2d(rank + (127 - i), r3d);
        if (t->bmp)
            pvr_poly_cxt_txr(&cxt, kPvrList[list], PVR_TXRFMT_ARGB1555 | PVR_TXRFMT_TWIDDLED, ow, oh, t->tex,
                             PVR_FILTER_NONE);
        else
            pvr_poly_cxt_txr(&cxt, kPvrList[list],
                             PVR_TXRFMT_PAL8BPP | PVR_TXRFMT_8BPP_PAL(d->e * 2 + 1) | PVR_TXRFMT_TWIDDLED, ow, oh,
                             t->tex, PVR_FILTER_NONE);
        cxt.txr.uv_clamp = PVR_UVCLAMP_UV;
        /* OBJ positions wrap at 512 x 256: draw every copy that is visible */
        for (wy = 0; wy < 2; wy++) {
            for (wx = 0; wx < 2; wx++) {
                float x0 = (float)((int)(a1 & 0x1FF) - wx * 512), y0 = (float)((int)(a0 & 0xFF) - wy * 256);
                CV a[CV_MAX], tmp[CV_MAX];
                int n = 4, k;
                if (x0 >= d->clip.x1 || x0 + bw <= d->clip.x0 || y0 >= d->clip.y1 || y0 + bh <= d->clip.y0) continue;
                quad_cv(a, x0, y0, x0 + bw, y0 + bh, z);
                if (affine) {
                    const u8 *m = oam + ((a1 >> 9) & 0x1F) * 0x20;
                    float pa = (float)(s16)Rd16(m + 0x06) / 256.0f, pb = (float)(s16)Rd16(m + 0x0E) / 256.0f;
                    float pc = (float)(s16)Rd16(m + 0x16) / 256.0f, pd = (float)(s16)Rd16(m + 0x1E) / 256.0f;
                    float cx = x0 + bw * 0.5f, cy = y0 + bh * 0.5f;
                    for (k = 0; k < 4; k++) {
                        float dx = a[k].x - cx, dy = a[k].y - cy;
                        a[k].u = pa * dx + pb * dy + ow * 0.5f;
                        a[k].v = pc * dx + pd * dy + oh * 0.5f;
                    }
                    n = clip_plane(a, n, tmp, 3, 0.0f, TRUE);
                    n = clip_plane(tmp, n, a, 3, (float)ow, FALSE);
                    n = clip_plane(a, n, tmp, 4, 0.0f, TRUE);
                    n = clip_plane(tmp, n, a, 4, (float)oh, FALSE);
                } else {
                    BOOL hf = (a1 & 0x1000) != 0, vf = (a1 & 0x2000) != 0;
                    for (k = 0; k < 4; k++) {
                        float u = a[k].x - x0, v = a[k].y - y0;
                        a[k].u = hf ? ow - u : u;
                        a[k].v = vf ? oh - v : v;
                    }
                }
                tex_poly_cut(vw, list, a, n, &d->clip, &cxt, &fx, (float)ow, (float)oh, cut, ncut);
            }
        }
    }
}

/* Stores x, y, z downwards from end (words 1-3 of a pvr_vertex_t at end - 4). */
static inline void st_xyz(u32 *end, float x, float y, float z) {
    __asm__ volatile("fmov.s %3,@-%0\n\tfmov.s %2,@-%0\n\tfmov.s %1,@-%0"
                     : "+r"(end) : "f"(x), "f"(y), "f"(z) : "memory");
}

static int sOutW, sOutH; /* the output size (PvrGpu_Present) */

/* Draws the current 3D lists as engine A's BG0. */
static void draw_3d(const View *vw, int list, const EngineDraw *d, int b0) {
    const Frame3d *r = &sF3[sF3Shown];
    const u32 *reg = sF.band[0][b0].reg;
    float hofs = (float)(Reg16(reg, R_BGHOFS(0)) & 0x1FF);
    Fx fx;
    u32 off, mulI, offI, add = 0, mul0, off0;
    float cx0, cx1, ax;
    pvr_dr_state_t dr;
    int i, li;
    BOOL was = sUnder3d;
    /* If the layer covers the whole picture, the PowerVR clips at its edges, so polygons
     * that reach outside are sent unclipped (see gpu3d.c, GPU3D_SIDES_BY_RENDERER). */
    BOOL whole = vw->ox + d->clip.x0 * vw->sx <= 0.5f && vw->ox + d->clip.x1 * vw->sx >= (float)sOutW - 0.5f &&
                 vw->oy + d->clip.y0 * vw->sy <= 0.5f && vw->oy + d->clip.y1 * vw->sy >= (float)sOutH - 0.5f;
    if (hofs >= 256.0f) hofs -= 512.0f;
    layer_fx(reg, 0, 0, 0, TRUE, &fx);
    off = gray(fx.off);
    sUnder3d = dim_of(-1, 0, &sUnderK, sUnderC); /* the clear color lies under all of the 3D */
    if (r->clear && list == (r->clearAlpha == 31 ? L_OP : L_TR)) {
        Rect c;
        u32 cc = r->clearColor;
        c.x0 = r->tv ? -(float)HW_TV_ORIGIN_X : 0.0f;
        c.y0 = r->tv ? -(float)HW_TV_ORIGIN_Y : 0.0f;
        c.x1 = c.x0 + (r->tv ? HW_TV_W : SCR_W);
        c.y1 = c.y0 + (r->tv ? HW_TV_H : SCR_H);
        if (c.x0 < d->clip.x0) c.x0 = d->clip.x0;
        if (c.y0 < d->clip.y0) c.y0 = d->clip.y0;
        if (c.x1 > d->clip.x1) c.x1 = d->clip.x1;
        if (c.y1 > d->clip.y1) c.y1 = d->clip.y1;
        if (c.x1 > c.x0 && c.y1 > c.y0)
            flat_quad(vw, list, &c, Z3_CLEAR, (cc & 31) / 31.0f * fx.mul + fx.off,
                      ((cc >> 5) & 31) / 31.0f * fx.mul + fx.off, ((cc >> 10) & 31) / 31.0f * fx.mul + fx.off,
                      r->clearAlpha / 31.0f);
    }
    sUnder3d = was;
    /* Polygons entirely inside go straight to the store queues. x is shifted by hofs before
     * the view. */
    cx0 = d->clip.x0 + hofs;
    cx1 = d->clip.x1 + hofs;
    ax = vw->ox - hofs * vw->sx;
    mulI = fx.mul >= 1.0f ? 256 : fx.mul <= 0.0f ? 0 : (u32)(fx.mul * 256.0f + 0.5f);
    /* The PowerVR adds the offset color to textured polygons only. For others it is added
     * to the vertex color. */
    offI = fx.off >= 1.0f ? 255 : fx.off <= 0.0f ? 0 : (u32)(fx.off * 255.0f + 0.5f);
    /* the layer's own values, since mulI and off change from list to list */
    mul0 = mulI;
    off0 = off;
    pvr_dr_init(&dr);
    for (li = 0; li < r->nlist; li++) {
        const Rec3d *rl = &sRec[r->slot[li]][r->buf[li]];
        int lastHdr = -1, end = rl->lfirst[list] + rl->lcount[list];
        /* list pixels to view pixels, and 1/w to depth, no farther than the base / Z3_RANGE */
        float zs = r->zbase[li] * rl->kz, zlo = r->zbase[li] * (1.0f / Z3_RANGE);
        float lsx = rl->sc * vw->sx, lax = ax + rl->ox * vw->sx;
        float lsy = rl->sc * vw->sy, lay = vw->oy + rl->oy * vw->sy;
        /* Indexed by how many of this list's folded quads a polygon is under: the factor
         * for its colors (of 256), the offset color if it is textured, what to add to its
         * colors if not, and the same as floats for the clipper. */
        u32 dMul[R3_DIMS + 1], dOff[R3_DIMS + 1], dAdd[R3_DIMS + 1];
        float dK[R3_DIMS + 1], dC[R3_DIMS + 1][3];
        BOOL dAny[R3_DIMS + 1];
        int lastUnder = -1;
        for (i = 0; i <= rl->ndim; i++) {
            dAny[i] = dim_of(li, i, &dK[i], dC[i]);
            dMul[i] = mul0;
            dOff[i] = off0;
            dAdd[i] = offI * 0x010101u;
            if (dAny[i]) {
                float m = dK[i] * fx.mul;
                dMul[i] = m >= 1.0f ? 256 : m <= 0.0f ? 0 : (u32)(m * 256.0f + 0.5f);
                dOff[i] = pack_color(dC[i][0] * fx.mul + fx.off, dC[i][1] * fx.mul + fx.off, dC[i][2] * fx.mul + fx.off, 0.0f);
                dAdd[i] = dOff[i];
            }
        }
        for (i = rl->lfirst[list]; i < end; i++) {
            const P3 *p = &rl->poly[i];
            const V3 *v = &rl->vtx[p->v0];
            int under = P3_UNDER(p->list);
            if (under != lastUnder) {
                lastUnder = under;
                mulI = dMul[under];
                off = dOff[under];
                add = lastHdr >= 0 && rl->key[lastHdr].tex ? 0 : dAdd[under];
            }
            if (whole || (p->x0 >= cx0 && p->x1 <= cx1 && p->y0 >= d->clip.y0 && p->y1 <= d->clip.y1)) {
                int k;
                if (sStat.on > 0) {
                    float bx0 = p->x0 < cx0 ? cx0 : p->x0, bx1 = p->x1 > cx1 ? cx1 : p->x1;
                    float by0 = p->y0 < d->clip.y0 ? d->clip.y0 : p->y0, by1 = p->y1 > d->clip.y1 ? d->clip.y1 : p->y1;
                    float ar = bx1 > bx0 && by1 > by0 ? (bx1 - bx0) * (by1 - by0) * vw->sx * vw->sy : 0.0f;
                    sStat.area[list] += ar;
                    /* RH_TRACE=2: lists the large polygons of one picture in 300 */
                    if (sStatDump && sFrame % 300 < 2 && ar > 3000.0f)
                        printf("pvr: big list %d (%d,%d)-(%d,%d) %.0f px tex %dx%d fmt %08lX dwrite %d\n", list, (int)p->x0,
                               (int)p->y0, (int)p->x1, (int)p->y1, (double)ar, rl->key[p->hdr].w, rl->key[p->hdr].h,
                               (unsigned long)rl->key[p->hdr].fmt, rl->key[p->hdr].dwrite);
                }
                if (p->hdr != lastHdr) { /* all strips after a header use it */
                    const u32 *hs = (const u32 *)&rl->hdr[p->hdr];
                    u32 *hd = (u32 *)pvr_dr_target(dr);
                    for (k = 0; k < 8; k++) hd[k] = hs[k];
                    pvr_dr_commit(hd);
                    lastHdr = p->hdr;
                    add = rl->key[lastHdr].tex ? 0 : dAdd[under];
                }
                for (k = 0; k < p->nv; k++) { /* vertices are in strip order (hw.h) */
                    const V3 *c = &v[k];
                    const u32 *ci = (const u32 *)c;
                    u32 *pv = (u32 *)pvr_dr_target(dr);
                    u32 a = c->argb;
                    float x = lax + c->x * lsx, y = lay + c->y * lsy, z = c->z * zs;
                    if (mulI != 256)
                        a = (a & 0xFF000000u) | ((((a >> 16) & 255) * mulI >> 8) << 16) |
                            ((((a >> 8) & 255) * mulI >> 8) << 8) | ((a & 255) * mulI >> 8);
                    if (add) {
                        u32 cr = ((a >> 16) & 255) + ((add >> 16) & 255), cg = ((a >> 8) & 255) + ((add >> 8) & 255);
                        u32 cb = (a & 255) + (add & 255);
                        a = (a & 0xFF000000u) | ((cr > 255 ? 255 : cr) << 16) | ((cg > 255 ? 255 : cg) << 8) |
                            (cb > 255 ? 255 : cb);
                    }
                    if (z < zlo) z = zlo;
                    /* pvr_vertex_t word by word: the SH-4's mov.l has a displacement, its
                     * fmov does not */
                    pv[0] = PVR_CMD_VERTEX | ((u32)(k == p->nv - 1) << 28); /* the last vertex gets EOL */
                    pv[4] = ci[2]; /* u and v unchanged */
                    pv[5] = ci[3];
                    pv[6] = a;
                    pv[7] = off;
                    st_xyz(pv + 4, x, y, z);
                    pvr_dr_commit(pv);
                }
            } else {
                /* clipped: texture coordinates are multiplied by 1/w for the clipper */
                CV a[CV_MAX], tmp[CV_MAX];
                int n = p->nv < CV_MAX ? p->nv : CV_MAX, k;
                BOOL plain = !rl->key[p->hdr].tex;
                float fm = dK[under] * fx.mul;
                float fr = plain ? dC[under][0] * fx.mul + fx.off : 0.0f, fg = plain ? dC[under][1] * fx.mul + fx.off : 0.0f;
                float fb = plain ? dC[under][2] * fx.mul + fx.off : 0.0f;
                for (k = 0; k < n; k++) {
                    const V3 *c0 = &v[HW_STRIP_POS(k, p->nv)]; /* back to polygon order */
                    u32 c = c0->argb;
                    float z = c0->z * zs;
                    a[k].x = c0->x * rl->sc + rl->ox - hofs;
                    a[k].y = c0->y * rl->sc + rl->oy;
                    a[k].z = z > zlo ? z : zlo;
                    a[k].u = c0->u * a[k].z;
                    a[k].v = c0->v * a[k].z;
                    a[k].r = ((c >> 16) & 255) / 255.0f * fm + fr;
                    a[k].g = ((c >> 8) & 255) / 255.0f * fm + fg;
                    a[k].b = (c & 255) / 255.0f * fm + fb;
                    a[k].a = (c >> 24) / 255.0f;
                }
                n = clip_rect(a, tmp, n, &d->clip);
                if (n < 3) continue;
                for (k = 0; k < n; k++) {
                    a[k].u /= a[k].z;
                    a[k].v /= a[k].z;
                }
                pvr_prim((void *)&rl->hdr[p->hdr], sizeof(pvr_poly_hdr_t));
                lastHdr = p->hdr;
                emit(vw, a, n, 1.0f, 1.0f, off);
            }
        }
    }
}

/* Draws engine d's layers of the given list, back to front. */
static void draw_engine(const View *vw, int list, const EngineDraw *d, int r3d) {
    int e = d->e, b, p, bg, base = d->order * RANK_ENGINE;
    BOOL under;
    const u32 *reg0 = sF.band[e][0].reg;
    u32 dispcnt0 = reg0[0];
    int dmode = (int)((dispcnt0 >> 16) & 3);
    BOOL powered = engine_powered(e);
    if (e == 1) dmode &= 1;

    /* the engine shows no layers: the first engine is then a plain color, the second
     * nothing */
    if (!powered || dmode != 1 || (dispcnt0 & DC_FORCED_BLANK)) {
        float c = (powered && (dmode == 0 || (dmode == 1 && (dispcnt0 & DC_FORCED_BLANK)))) ? 1.0f : 0.0f;
        if (list == L_OP && (d->order == 0 || c > 0.0f)) flat_quad(vw, L_OP, &d->clip, z_2d(base, r3d), c, c, c, 1.0f);
        return;
    }

    /* layers under the 3D are affected by its folded quads (the 3D's own rank is r3d) */
    under = r3d != 0x7FFFFFFF && dim_of(-1, 0, &sUnderK, sUnderC);
    sUnder3d = under && base < r3d;
    for (b = 0; b < sF.nband[e]; b++) {
        Rect r;
        if (d->order == 0 && list == L_OP && band_rect(d, b, &r)) {
            const u32 *reg = sF.band[e][b].reg;
            u32 c = Rd16(sF.palette + e * 0x400) & 0x7FFF;
            Fx fx;
            layer_fx(reg, LAYER_BD, 0, 0, FALSE, &fx);
            flat_quad(vw, L_OP, &r, z_2d(base, r3d), (c & 31) / 31.0f * fx.mul + fx.off,
                      ((c >> 5) & 31) / 31.0f * fx.mul + fx.off, ((c >> 10) & 31) / 31.0f * fx.mul + fx.off, 1.0f);
        }
    }

    for (p = 3; p >= 0; p--) {
        for (bg = 3; bg >= 0; bg--) {
            if (!(d->layers & (1 << bg))) continue;
            for (b = 0; b < sF.nband[e]; b++) {
                const u32 *reg = sF.band[e][b].reg;
                u32 dispcnt = reg[0], cnt = Reg16(reg, R_BGCNT(bg));
                int k, rank = base + slot_of(p, bg) * 256;
                if (!(dispcnt & (0x100u << bg)) || (int)(cnt & 3) != p) continue;
                sUnder3d = under && rank < r3d;
                if ((dispcnt & DC_FORCED_BLANK) || ((dispcnt >> 16) & 3) != 1) continue;
                k = bg_kind(e, dispcnt, bg);
                if (k == BGK_TEXT) draw_text_bg(vw, list, d, b, bg, z_2d(rank, r3d));
                else if (k == BGK_EXT && bg_is_bmp16(cnt)) draw_bmp_bg(vw, list, d, b, bg, z_2d(rank, r3d));
                else if (k == BGK_3D && b == 0 && sF3Shown >= 0) draw_3d(vw, list, d, b);
            }
        }
        sUnder3d = under && base + slot_of(p, LAYER_OBJ) * 256 < r3d;
        if ((d->layers & 0x10) && (dispcnt0 & DC_OBJ_ON))
            draw_objs(vw, list, d, p, base + slot_of(p, LAYER_OBJ) * 256, r3d);
    }
    sUnder3d = FALSE;
}

/* Which engines a view shows, in what order, and the 3D's rank among their layers. */
static int view_engines(const CompositorView *v, EngineDraw *d, int *r3d) {
    int n = 0, i;
    if (v->screen == PORT_SCREEN_TV) {
        int lower = (sF.tv & HW_TV_B_UNDER) ? 1 : 0;
        for (i = 0; i < 2; i++) {
            EngineDraw *x = &d[n++];
            x->e = i ? lower ^ 1 : lower;
            x->order = i;
            x->layers = (int)HW_TV_LAYERS(sF.tv, x->e);
            x->tv = TRUE;
            x->clip.x0 = -(float)HW_TV_ORIGIN_X;
            x->clip.y0 = -(float)HW_TV_ORIGIN_Y;
            x->clip.x1 = (float)(HW_TV_W - HW_TV_ORIGIN_X);
            x->clip.y1 = (float)(HW_TV_H - HW_TV_ORIGIN_Y);
            if (i && (sF.tv & HW_TV_OVER_DS)) {
                x->clip.x0 = 0.0f;
                x->clip.y0 = 0.0f;
                x->clip.x1 = (float)SCR_W;
                x->clip.y1 = (float)SCR_H;
            }
            if (i && !x->layers) n--;
        }
    } else {
        int top = (sF.powcnt1 & 0x8000) ? 0 : 1;
        d[0].e = v->screen == PORT_SCREEN_TOP ? top : top ^ 1;
        d[0].order = 0;
        d[0].layers = 0x1F;
        d[0].tv = FALSE;
        d[0].clip.x0 = 0.0f;
        d[0].clip.y0 = 0.0f;
        d[0].clip.x1 = (float)SCR_W;
        d[0].clip.y1 = (float)SCR_H;
        n = 1;
    }
    *r3d = 0x7FFFFFFF;
    for (i = 0; i < n; i++) {
        const u32 *reg = sF.band[0][0].reg;
        if (d[i].e == 0 && (d[i].layers & 1) && (reg[0] & DC_BG0_3D) && (reg[0] & 0x100))
            *r3d = d[i].order * RANK_ENGINE + slot_of((int)(Reg16(reg, R_BGCNT(0)) & 3), 0) * 256;
    }
    return n;
}

static void view_map(const CompositorView *v, View *vw) {
    if (v->screen == PORT_SCREEN_TV) {
        vw->sx = (float)v->dst.w / HW_TV_W;
        vw->sy = (float)v->dst.h / HW_TV_H;
        vw->ox = v->dst.x + HW_TV_ORIGIN_X * vw->sx;
        vw->oy = v->dst.y + HW_TV_ORIGIN_Y * vw->sy;
    } else {
        vw->sx = (float)v->dst.w / SCR_W;
        vw->sy = (float)v->dst.h / SCR_H;
        vw->ox = (float)v->dst.x;
        vw->oy = (float)v->dst.y;
    }
}

/* State of the frame drawn last, to recognise one that would look the same: the latched 2D
 * state (sFHash), the VRAM pages, the 3D lists (s3dSerial), the views and the readout. The
 * game makes 30 pictures a second, so in play this is every other frame. */
static struct {
    BOOL have;
    u32 changes, serial3d, hud, hash[2];
    int outW, outH, count;
    CompositorView views[PORT_SCREEN_COUNT];
} L;

/* Why the frame differs from the one drawn last, as an index into gPvrTotals.differ, or -1
 * if it does not. */
static int frame_differs(const CompositorFrame *frame) {
    u32 hud = DcHud_Serial();
    if (!L.have) return 2;
    if (L.changes != sChanges) return 0;
    if (L.serial3d != s3dSerial) return 1;
    if (L.hud != hud || L.outW != frame->outW || L.outH != frame->outH || L.count != frame->count ||
        memcmp(L.views, frame->views, (size_t)frame->count * sizeof L.views[0])) return 2;
    if (L.hash[0] != sFHash[0] || L.hash[1] != sFHash[1]) return 3;
    return -1;
}

/* Records the frame being drawn for that comparison. */
static void frame_drawn(const CompositorFrame *frame, int why) {
    u32 hud = DcHud_Serial();
    gPvrTotals.differ[why]++;
    L.have = TRUE;
    L.changes = sChanges;
    L.serial3d = s3dSerial;
    L.hud = hud;
    L.hash[0] = sFHash[0];
    L.hash[1] = sFHash[1];
    L.outW = frame->outW;
    L.outH = frame->outH;
    L.count = frame->count;
    memcpy(L.views, frame->views, sizeof L.views);
}

/* A frame counts as late two refreshes past its due time. With less, the game's long
 * frames, which the short ones after them make up for, would lose pictures. */
#define LATE_NS 33400000ull

/* A frame without views, before the game's first tv screen (port/rt/main.c, g_tvBlank): a
 * black quad over the whole picture. An empty scene shows the background color on the
 * console, but some emulators keep the last picture. */
static void black_screen(const CompositorFrame *frame) {
    pvr_poly_cxt_t cxt;
    pvr_poly_hdr_t h;
    pvr_vertex_t v;
    int i;
    pvr_poly_cxt_col(&cxt, PVR_LIST_OP_POLY);
    cxt.gen.culling = PVR_CULLING_NONE;
    cxt.depth.comparison = PVR_DEPTHCMP_ALWAYS;
    pvr_poly_compile(&h, &cxt);
    pvr_prim(&h, sizeof h);
    for (i = 0; i < 4; i++) {
        v.flags = i == 3 ? PVR_CMD_VERTEX_EOL : PVR_CMD_VERTEX;
        v.x = (i & 1) ? (float)frame->outW : 0.0f;
        v.y = (i & 2) ? 0.0f : (float)frame->outH;
        v.z = 1.0f;
        v.u = v.v = 0.0f;
        v.argb = 0xFF000000u;
        v.oargb = 0;
        pvr_prim(&v, sizeof v);
    }
}

/* Platform_BeforePace calls this with the time left before the frame is due (port.c). */
void PvrGpu_Ahead(void) { tex_ahead(); }

char gPvrOutcome; /* what PvrGpu_Present did with the last frame (RH_FLIPLOG, dc_flip.c) */

void PvrGpu_Present(const CompositorFrame *frame) {
    static int skip = -1; /* RH_NOSKIP=1: send every frame, changed or not */
    static int drop = -1; /* RH_NODROP=1: send late frames' pictures too */
    static BOOL drewLast, droppedLast, halfLast;
    int list, i, why = 2;
    BOOL new3d;
    u64 t0, t1;
    t0 = timer_ns_gettime64();
    if (skip < 0) skip = getenv("RH_NOSKIP") == NULL;
    if (drop < 0) drop = getenv("RH_NODROP") == NULL;
    if (sHaveFrame && frame->count <= PORT_SCREEN_COUNT) {
        why = frame_differs(frame);
        if (why < 0 && skip) {
            /* send nothing: the PowerVR keeps showing its picture */
            gPvrTotals.same++;
            gPvrOutcome = 's';
            drewLast = droppedLast = FALSE;
            return;
        }
        /* Dual 3D makes one picture in two frames, with a list in each. If only the lower
         * list is new, wait for the next frame's upper one, so that both come from the same
         * turn of the game's loop. Never two frames in a row. */
        if (why == 1 && sF3Half && !halfLast && skip) {
            halfLast = TRUE;
            gPvrOutcome = 'h';
            drewLast = droppedLast = FALSE;
            return;
        }
        halfLast = FALSE;
        if (why < 0) why = 2;
        /* Drop a late frame's picture so the sound keeps up. Never two in a row, and only when
         * every frame is drawn; at half rate it would save nothing. */
        if (tex_holding()) {
            gPvrOutcome = 'H';
            drewLast = droppedLast = FALSE;
            return;
        }
        if (drop && drewLast && !droppedLast && t0 > Port_FrameDueNs() + LATE_NS) {
            gPvrTotals.dropped++;
            gPvrOutcome = 'X';
            droppedLast = TRUE;
            return;
        }
    }
    drewLast = TRUE;
    droppedLast = FALSE;
    gPvrOutcome = 'd';
    new3d = !L.have || L.serial3d != s3dSerial;
    frame_drawn(frame, why);
    sOutW = frame->outW;
    sOutH = frame->outH;
    pvr_wait_ready();
    t1 = timer_ns_gettime64();
    sStat.nsWait += t1 - t0;
    gPvrTotals.nsWait += t1 - t0;
    if (sHaveFrame) palette_upload(sF.palette);
    pvr_scene_begin();
    for (list = 0; list < L_COUNT; list++) {
        pvr_list_begin(kPvrList[list]);
        for (i = 0; i < frame->count && sHaveFrame; i++) {
            const CompositorView *v = &frame->views[i];
            EngineDraw d[2];
            View vw;
            int n, k, r3d;
            if (v->screen == PORT_SCREEN_TV && !sF.tv) continue;
            view_map(v, &vw);
            n = view_engines(v, d, &r3d);
            for (k = 0; k < n; k++) draw_engine(&vw, list, &d[k], r3d);
        }
        if (list == L_OP && frame->count == 0) black_screen(frame);
        if (list == L_OP) DcHud_Draw();
        pvr_list_finish();
    }
    pvr_scene_finish();
    DcFlip_Sent(new3d);
    t1 = timer_ns_gettime64() - t1;
    sStat.nsPresent += t1;
    gPvrTotals.nsPresent += t1;
}

void PvrGpu_Init(void) {
    int i, x, y;
    for (i = 0; i < 1024; i++) {
        u32 v = 0;
        int k;
        for (k = 0; k < 10; k++) v |= (u32)((i >> k) & 1) << (2 * k);
        sTw[i] = v;
    }
    for (y = 0; y < 8; y++)
        for (x = 0; x < 8; x++) sTile8[y * 8 + x] = (u8)(sTw[y] | (sTw[x] << 1));
    for (i = 0; i < 64; i++) sCol6[i] = (u8)(i * 255 / 63);
    for (i = 0; i < 32; i++) sAlpha5[i] = (u8)(i * 255 / 31);
    {
        pvr_poly_cxt_t cxt;
        pvr_poly_hdr_t near, lin;
        pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565, 8, 8, 0, PVR_FILTER_NONE);
        pvr_poly_compile(&near, &cxt);
        pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565, 8, 8, 0, PVR_FILTER_BILINEAR);
        pvr_poly_compile(&lin, &cxt);
        sFilterBits = ((const u32 *)&near)[2] ^ ((const u32 *)&lin)[2];
    }
    pvr_set_pal_format(PVR_PAL_ARGB1555);
    PVR_SET(PT_ALPHA_REF, 0x80);
    pvr_set_zclip(1e-10f);
}
