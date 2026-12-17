/*
 * The texture cache and triangle batches shared by the hardware renderers (gpu_shared.h).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gpu_shared.h"
#include "hw.h"

GpuStat gGpuStat = { -1 };
GpuVtx *gGpuVtx;
float *gGpuPrev;
GpuBatch *gGpuBatch;
static int sVtxCap, sBatchCap;

#define TEX_BUCKETS 1024
#define TEX_MAX 3000

static const GpuTexBackend *sBack;
static GpuTex *sBuckets[TEX_BUCKETS];
static int sNtex;
static u32 sFrame;

/* ==================================================================== */
/* Texture cache                                                        */
/* ==================================================================== */

/* Copies 3D texture memory (slots 0-3) or texture palette memory (slots 0-5) through the 16 KB
 * pages as currently mapped. Unmapped pages read as 0. */
void GpuTex_Read(int pal, u32 addr, u32 len, u8 *out) {
    while (len) {
        u32 page = addr >> 14, off = addr & 0x3FFF, n = 0x4000 - off;
        const u8 *p = pal ? (page < 6 ? vram_texpal_ptr(page << 14) : NULL) : vram_tex_ptr((page & 31) << 14);
        if (n > len) n = len;
        if (p) memcpy(out, p + off, n);
        else memset(out, 0, n);
        out += n;
        addr += n;
        len -= n;
    }
}

/* For each VRAM page, the generation at which it was last seen written (hw_vram_dirty). A texture
 * found current at generation g is still current if none of its pages is newer and its ranges map
 * to the same pages. This avoids hashing every texture every frame. */
static u32 sPageGen[HW_VRAM_PAGES];

static u32 sGen = 1, sMapGen;

static void ScanDirty(void) {
    int i;
    sGen++;
    if (sMapGen != hw_vram_map_gen) { /* all of VRAM was replaced */
        sMapGen = hw_vram_map_gen;
        for (i = 0; i < HW_VRAM_PAGES; i++) sPageGen[i] = sGen;
    }
    for (i = 0; i < HW_VRAM_PAGES; i++) {
        if (hw_vram_dirty[i]) {
            hw_vram_dirty[i] = 0;
            sPageGen[i] = sGen;
        }
    }
}

/* The newest generation among the pages a texture or palette range maps to. Mixes the places it
 * maps to into *sig. */
static u32 RangeGen(int pal, u32 addr, u32 len, u32 *sig) {
    u32 g = 0;
    while (len) {
        u32 page = addr >> 14, off = addr & 0x3FFF, n = 0x4000 - off;
        const u8 *p = pal ? (page < 6 ? vram_texpal_ptr(page << 14) : NULL) : vram_tex_ptr((page & 31) << 14);
        if (n > len) n = len;
        *sig = (*sig ^ (u32)(p ? p - hw_vram + 1 : 0)) * 0x01000193u;
        if (p && (u32)(p - hw_vram) < VRAM_TOTAL) {
            u32 a = (u32)(p - hw_vram) + off, pg = a >> HW_VRAM_PAGE_SHIFT, last = (a + n - 1) >> HW_VRAM_PAGE_SHIFT;
            for (; pg <= last && pg < HW_VRAM_PAGES; pg++)
                if (sPageGen[pg] > g) g = sPageGen[pg];
        }
        addr += n;
        len -= n;
    }
    return g;
}

static u64 Hash(const u8 *p, u32 len, u64 h) {
    u32 i;
    for (i = 0; i + 8 <= len; i += 8) {
        u64 v;
        memcpy(&v, p + i, 8);
        h = (h ^ v) * 0x100000001B3ull;
        h ^= h >> 29;
    }
    for (; i < len; i++) h = (h ^ p[i]) * 0x100000001B3ull;
    return h;
}

static u8 sTexBuf[1024 * 1024 * 2 + 0x10000];
static u8 sPalBuf[0x18000];
static u32 sRgba[1024 * 1024];

static u32 TexBytes(int fmt, int w, int h) {
    static const u8 kBits[8] = { 0, 8, 2, 4, 8, 2, 8, 16 };
    return (u32)w * (u32)h * kBits[fmt] / 8;
}

static u32 PalBase(int fmt, u32 pltt) {
    return fmt == 2 ? (pltt & 0x1FFF) << 3 : (pltt & 0x1FFF) << 4;
}

/* Address of the 4x4-compressed format's index data: in slot 1, at a place given by the texel
 * data's offset in slot 0 or 2. */
static u32 Fmt5Index(u32 addr) {
    return 0x20000 + ((addr & 0x1FFFF) >> 1) + ((((addr >> 17) & 3) == 2) ? 0x10000 : 0);
}

static u32 Rgba(u16 c, int a5) {
    u32 r = c & 31, g = (c >> 5) & 31, b = (c >> 10) & 31, a = (u32)(a5 * 255 + 15) / 31;
    r = (r << 3) | (r >> 2);
    g = (g << 3) | (g >> 2);
    b = (b << 3) | (b >> 2);
    return r | (g << 8) | (b << 16) | (a << 24);
}

static u16 PalAt(u32 ofs) {
    if (ofs + 1 >= sizeof sPalBuf) return 0;
    return (u16)(sPalBuf[ofs] | (sPalBuf[ofs + 1] << 8));
}

static u16 Mix555(u16 a, u16 b, int wa, int wb) {
    int div = wa + wb, k;
    u16 r = 0;
    for (k = 0; k < 15; k += 5) {
        int ca = (a >> k) & 31, cb = (b >> k) & 31;
        r |= (u16)(((ca * wa + cb * wb) / div) << k);
    }
    return r;
}

/* Decodes the texture in sTexBuf with the palette in sPalBuf into sRgba, like tex_sample in
 * gpu3d.c. */
static void TexDecode(u32 param, int w, int h, u32 *palLen) {
    int fmt = (int)((param >> 26) & 7), col0 = (int)((param >> 29) & 1);
    u32 n = (u32)w * (u32)h, i;
    const u8 *d = sTexBuf;
    u32 maxPal = 0;
    switch (fmt) {
    case 1:
        for (i = 0; i < n; i++) {
            int v = d[i], a = v >> 5;
            sRgba[i] = Rgba(PalAt((v & 31) * 2u), (a << 2) | (a >> 1));
        }
        maxPal = 64;
        break;
    case 2:
        for (i = 0; i < n; i++) {
            int v = (d[i >> 2] >> ((i & 3) * 2)) & 3;
            sRgba[i] = Rgba(PalAt((u32)v * 2), v == 0 && col0 ? 0 : 31);
        }
        maxPal = 8;
        break;
    case 3:
        for (i = 0; i < n; i++) {
            int v = (d[i >> 1] >> ((i & 1) * 4)) & 15;
            sRgba[i] = Rgba(PalAt((u32)v * 2), v == 0 && col0 ? 0 : 31);
        }
        maxPal = 32;
        break;
    case 4:
        for (i = 0; i < n; i++) sRgba[i] = Rgba(PalAt(d[i] * 2u), d[i] == 0 && col0 ? 0 : 31);
        maxPal = 512;
        break;
    case 5: {
        const u8 *idx = sTexBuf + TexBytes(5, w, h);
        int bx, by, x, y;
        for (by = 0; by < h / 4; by++) {
            for (bx = 0; bx < w / 4; bx++) {
                u32 blk = (u32)(by * (w / 4) + bx);
                u16 info = (u16)(idx[blk * 2] | (idx[blk * 2 + 1] << 8));
                u32 base = (info & 0x3FFF) * 4u;
                int mode = info >> 14;
                u16 p0 = PalAt(base), p1 = PalAt(base + 2), p2 = PalAt(base + 4), p3 = PalAt(base + 6);
                if (base + 8 > maxPal) maxPal = base + 8;
                for (y = 0; y < 4; y++) {
                    u8 row = d[blk * 4 + (u32)y];
                    for (x = 0; x < 4; x++) {
                        int code = (row >> (x * 2)) & 3, a = 31;
                        u16 c;
                        if (code == 0) c = p0;
                        else if (code == 1) c = p1;
                        else if (mode == 2) c = code == 2 ? p2 : p3;
                        else if (mode == 0) { c = p2; if (code == 3) a = 0; }
                        else if (mode == 1) { c = code == 2 ? Mix555(p0, p1, 1, 1) : 0; if (code == 3) a = 0; }
                        else c = code == 2 ? Mix555(p0, p1, 5, 3) : Mix555(p0, p1, 3, 5);
                        sRgba[(u32)(by * 4 + y) * (u32)w + (u32)(bx * 4 + x)] = Rgba(c, a);
                    }
                }
            }
        }
        break;
    }
    case 6:
        for (i = 0; i < n; i++) sRgba[i] = Rgba(PalAt((d[i] & 7) * 2u), d[i] >> 3);
        maxPal = 16;
        break;
    case 7:
        for (i = 0; i < n; i++) {
            u16 v = (u16)(d[i * 2] | (d[i * 2 + 1] << 8));
            sRgba[i] = Rgba(v, (v & 0x8000) ? 31 : 0);
        }
        break;
    default:
        break;
    }
    *palLen = maxPal;
}

/* RangeGen over everything a texture reads. */
static u32 TexGen(u32 param, u32 pltt, int w, int h, u32 palLen, u32 *sig) {
    int fmt = (int)((param >> 26) & 7);
    u32 addr = (param & 0xFFFF) << 3, g, g2;
    *sig = 0x811C9DC5u;
    g = RangeGen(0, addr, TexBytes(fmt, w, h), sig);
    if (fmt == 5) {
        g2 = RangeGen(0, Fmt5Index(addr), (u32)(w / 4) * (u32)(h / 4) * 2, sig);
        if (g2 > g) g = g2;
    }
    if (fmt != 7) {
        g2 = RangeGen(1, PalBase(fmt, pltt), palLen > sizeof sPalBuf ? (u32)sizeof sPalBuf : palLen, sig);
        if (g2 > g) g = g2;
    }
    return g;
}

/* Copies a texture's data and palette into sTexBuf and sPalBuf. Returns their hash. */
static u64 TexFetch(u32 param, u32 pltt, int w, int h, u32 palLen) {
    int fmt = (int)((param >> 26) & 7);
    u32 addr = (param & 0xFFFF) << 3, len = TexBytes(fmt, w, h);
    u64 hsh = 0xCBF29CE484222325ull;
    gGpuStat.hashes++;
    gGpuStat.hashBytes += len + palLen;
    GpuTex_Read(0, addr, len, sTexBuf);
    hsh = Hash(sTexBuf, len, hsh);
    if (fmt == 5) {
        u32 ilen = (u32)(w / 4) * (u32)(h / 4) * 2;
        GpuTex_Read(0, Fmt5Index(addr), ilen, sTexBuf + len);
        hsh = Hash(sTexBuf + len, ilen, hsh);
    }
    if (fmt != 7) {
        u32 pal = PalBase(fmt, pltt);
        if (palLen > sizeof sPalBuf) palLen = sizeof sPalBuf;
        memset(sPalBuf, 0, palLen + 2);
        GpuTex_Read(1, pal, palLen, sPalBuf);
        hsh = Hash(sPalBuf, palLen, hsh ^ 0x9E3779B97F4A7C15ull);
    }
    return hsh;
}

static void TexEvict(void) {
    int b;
    for (b = 0; b < TEX_BUCKETS; b++) {
        GpuTex **pp = &sBuckets[b];
        while (*pp) {
            GpuTex *e = *pp;
            if (sFrame - e->used > 600) {
                *pp = e->next;
                sBack->destroy(e->tex);
                free(e);
                sNtex--;
            } else {
                pp = &e->next;
            }
        }
    }
}

void GpuTex_Clear(void) {
    if (!sBack) return;
    int b;
    for (b = 0; b < TEX_BUCKETS; b++) {
        while (sBuckets[b]) {
            GpuTex *e = sBuckets[b];
            sBuckets[b] = e->next;
            sBack->destroy(e->tex);
            free(e);
        }
    }
    sNtex = 0;
}

/* The backend's texture for the DS texture (param, pltt), brought up to date with VRAM. */
GpuTex *GpuTex_Get(u32 param, u32 pltt) {
    int fmt = (int)((param >> 26) & 7);
    u32 key = param & 0x3FF0FFFF;
    u32 pk = fmt == 7 ? 0 : pltt & 0x1FFF;
    u32 b = ((key * 0x9E3779B1u) ^ (pk * 0x85EBCA77u)) >> 22;
    int w = 8 << ((param >> 20) & 7), h = 8 << ((param >> 23) & 7);
    GpuTex *e;
    u64 hsh;
    u32 palLen;
    for (e = sBuckets[b & (TEX_BUCKETS - 1)]; e; e = e->next) {
        if (e->key == key && e->pltt == pk) break;
    }
    if (e && e->checked == sFrame) {
        e->used = sFrame;
        return e;
    }
    if (e) {
        u32 sig, g = TexGen(param, pltt, w, h, e->palLen, &sig);
        if (sig == e->sig && g <= e->gen) { /* nothing it reads was written since */
            static int chk = -1, bad;
            if (chk < 0) chk = getenv("RH_GLTEXCHECK") != NULL;
            if (chk && TexFetch(param, pltt, w, h, e->palLen) != e->hash && bad++ < 20)
                fprintf(stderr, "TEXCHECK stale %08X %04X frame %u\n", param, pltt, sFrame);
            e->checked = e->used = sFrame;
            return e;
        }
    }
    palLen = e ? e->palLen : (fmt == 4 ? 512 : fmt == 1 ? 64 : fmt == 3 ? 32 : fmt == 6 ? 16 : fmt == 2 ? 8 : 0x18000);
    if (fmt == 5 && !e) palLen = 0x18000;
    hsh = TexFetch(param, pltt, w, h, palLen);
    if (e && e->hash == hsh) {
        e->checked = e->used = sFrame;
        TexGen(param, pltt, w, h, e->palLen, &e->sig);
        e->gen = sGen;
        return e;
    }
    if (!e) {
        if (sNtex >= TEX_MAX) TexEvict();
        e = (GpuTex *)calloc(1, sizeof *e);
        if (!e) return NULL;
        e->key = key;
        e->pltt = pk;
        e->w = w;
        e->h = h;
        e->tex = sBack->create(w, h);
        e->next = sBuckets[b & (TEX_BUCKETS - 1)];
        sBuckets[b & (TEX_BUCKETS - 1)] = e;
        sNtex++;
    }
    TexDecode(param, w, h, &e->palLen);
    if (fmt == 5 || e->palLen != palLen) hsh = TexFetch(param, pltt, w, h, e->palLen); /* only the palette used */
    e->hash = hsh;
    e->checked = e->used = sFrame;
    TexGen(param, pltt, w, h, e->palLen, &e->sig);
    e->gen = sGen;
    gGpuStat.uploads++;
    sBack->upload(e->tex, w, h, sRgba);
    return e;
}

void GpuTex_Init(const GpuTexBackend *back) {
    GpuTex_Clear();
    sBack = back;
}

int GpuTex_Count(void) {
    return sNtex;
}

/* Starts a 3D frame: finds the VRAM pages written since the last one, and frees textures that have
 * not been used for a long time. */
void GpuTex_Frame(void) {
    sFrame++;
    ScanDirty();
    if (sNtex > TEX_MAX / 2 && (sFrame & 63) == 0) TexEvict();
}

/* ==================================================================== */
/* Batches                                                              */
/* ==================================================================== */

static const HwPoly *sSortPoly;

static int PolyCmp(const void *pa, const void *pb) {
    int ia = *(const int *)pa, ib = *(const int *)pb;
    const HwPoly *a = &sSortPoly[ia], *b = &sSortPoly[ib];
    if (a->ymax != b->ymax) return a->ymax - b->ymax;
    if (a->ymin != b->ymin) return a->ymin - b->ymin;
    return ia - ib;
}

static BOOL PolyTranslucent(const HwPoly *p) {
    int a = (int)((p->attr >> 16) & 31);
    int fmt = (int)((p->tex >> 26) & 7);
    return (a != 0 && a != 31) || fmt == 1 || fmt == 6;
}

static void VtxReserve(int n) {
    if (n > sVtxCap) {
        sVtxCap = n + 4096;
        gGpuVtx = (GpuVtx *)realloc(gGpuVtx, sizeof(GpuVtx) * (size_t)sVtxCap);
        gGpuPrev = (float *)realloc(gGpuPrev, sizeof(float) * 2 * (size_t)sVtxCap);
    }
}

static void BatchReserve(int n) {
    if (n > sBatchCap) {
        sBatchCap = n + 256;
        gGpuBatch = (GpuBatch *)realloc(gGpuBatch, sizeof(GpuBatch) * (size_t)sBatchCap);
    }
}

static void PutVtx(GpuVtx *o, const HwVtx *v, float x, float y) {
    o->x = x;
    o->y = y;
    o->z = (float)v->z;
    o->w = (float)(v->w > 0 ? v->w : 1);
    o->r = (float)v->col[0];
    o->g = (float)v->col[1];
    o->b = (float)v->col[2];
    o->s = (float)v->tc[0];
    o->t = (float)v->tc[1];
}

/* Appends the triangles of polygon p to gGpuVtx at *nv, with coordinates multiplied by k. A polygon
 * without width or height in whole pixels becomes the line of pixels that the software renderer
 * draws. */
static void PolyVerts(const HwAccelList *l, const HwPoly *p, float k, int *nv) {
    const HwVtx *v = &l->vtx[p->v0];
    const float *sub = l->sub ? l->sub + (size_t)p->v0 * 2 : NULL;
    int n = p->nv, i, xmin = 0x7FFFFFFF, xmax = -0x7FFFFFFF, ymin = 0x7FFFFFFF, ymax = -0x7FFFFFFF;
    GpuVtx *o;
    for (i = 0; i < n; i++) {
        if (v[i].x < xmin) xmin = v[i].x;
        if (v[i].x > xmax) xmax = v[i].x;
        if (v[i].y < ymin) ymin = v[i].y;
        if (v[i].y > ymax) ymax = v[i].y;
    }
    if (xmin == xmax || ymin == ymax) {
        float x0 = (float)xmin * k, x1 = (float)(xmax > xmin ? xmax : xmin + 1) * k;
        float y0 = (float)ymin * k, y1 = (float)(ymax > ymin ? ymax : ymin + 1) * k;
        VtxReserve(*nv + 6);
        o = gGpuVtx + *nv;
        PutVtx(&o[0], &v[0], x0, y0);
        PutVtx(&o[1], &v[0], x1, y0);
        PutVtx(&o[2], &v[0], x1, y1);
        PutVtx(&o[3], &v[0], x0, y0);
        PutVtx(&o[4], &v[0], x1, y1);
        PutVtx(&o[5], &v[0], x0, y1);
        for (i = 0; i < 6; i++) gGpuPrev[(*nv + i) * 2] = o[i].x, gGpuPrev[(*nv + i) * 2 + 1] = o[i].y;
        *nv += 6;
        return;
    }
    VtxReserve(*nv + (n - 2) * 3);
    o = gGpuVtx + *nv;
    for (i = 1; i + 1 < n; i++) {
        int c[3], j;
        c[0] = 0;
        c[1] = i;
        c[2] = i + 1;
        for (j = 0; j < 3; j++) {
            const HwVtx *s = &v[c[j]];
            float x = sub ? sub[c[j] * 2] * k : (float)s->x * k;
            float y = sub ? sub[c[j] * 2 + 1] * k : (float)s->y * k;
            gGpuPrev[(o - gGpuVtx) * 2] = l->prev && sub ? l->prev[(p->v0 + c[j]) * 2] * k : x;
            gGpuPrev[(o - gGpuVtx) * 2 + 1] = l->prev && sub ? l->prev[(p->v0 + c[j]) * 2 + 1] * k : y;
            PutVtx(o++, s, x, y);
        }
    }
    *nv += (n - 2) * 3;
}

static BOOL SameBatch(const GpuBatch *a, const HwPoly *p, BOOL trans) {
    if (a->trans != trans || a->attr != p->attr) return FALSE;
    if (((p->tex >> 26) & 7) == 0 && ((a->tex >> 26) & 7) == 0) return TRUE;
    return a->tex == p->tex && a->pltt == p->pltt;
}


/* Converts the polygons of list l to triangles in gGpuVtx (frame pixels times S) and batches in
 * gGpuBatch. The opaque polygons come first, in the software renderer's order, then the translucent
 * ones, sorted the same way or, with manual sort, in the order sent. */
void GpuBatch_Build(const HwAccel3d *f, const HwAccelList *l, int S, int *nvOut, int *nbOut) {
    static int opq[4096], trn[4096];
    int nO = 0, nT = 0, i, nv = 0, nb = 0, pass;
    float k = (float)S / (float)(f->scale > 0 ? f->scale : 1);
    const HwAccelList *lst = l;
    HwAccelList lw;

    /* At scale 1, use the software renderer's whole pixels. */
    if (S == 1 && l->sub) {
        lw = *l;
        lw.sub = NULL;
        lst = &lw;
    }
    for (i = 0; i < l->npoly && i < 4096; i++) {
        const HwPoly *p = &l->poly[i];
        if (((p->attr >> 4) & 3) == 3) continue; /* shadow polygons are not drawn */
        if (p->nv < 3) continue;
        if (PolyTranslucent(p)) trn[nT++] = i;
        else opq[nO++] = i;
    }
    sSortPoly = l->poly;
    qsort(opq, (size_t)nO, sizeof(int), PolyCmp);
    if (!(l->swapParam & 1)) qsort(trn, (size_t)nT, sizeof(int), PolyCmp);

    BatchReserve(nO + nT);
    for (pass = 0; pass < 2; pass++) {
        const int *list = pass ? trn : opq;
        int cnt = pass ? nT : nO;
        for (i = 0; i < cnt; i++) {
            const HwPoly *p = &l->poly[list[i]];
            GpuBatch *b;
            int before = nv;
            PolyVerts(lst, p, k, &nv);
            if (nb && SameBatch(&gGpuBatch[nb - 1], p, pass != 0) && gGpuBatch[nb - 1].first + gGpuBatch[nb - 1].count == before) {
                gGpuBatch[nb - 1].count += nv - before;
                continue;
            }
            b = &gGpuBatch[nb++];
            b->first = before;
            b->count = nv - before;
            b->attr = p->attr;
            b->tex = p->tex;
            b->pltt = p->pltt;
            b->trans = pass != 0;
            b->wire = ((p->attr >> 16) & 31) == 0;
        }
    }
    *nvOut = nv;
    *nbOut = nb;
}

void GpuBatch_Free(void) {
    free(gGpuVtx);
    free(gGpuPrev);
    gGpuPrev = NULL;
    free(gGpuBatch);
    gGpuVtx = NULL;
    gGpuBatch = NULL;
    sVtxCap = sBatchCap = 0;
}
