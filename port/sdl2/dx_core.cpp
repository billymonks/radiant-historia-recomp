/*
 * Direct3D 11 behind vk_core.h's functions (dx_core.h).
 *
 * With gVk.d3d set, each function of vk_core.c calls its Dx_ version here, and the handles are
 * Direct3D objects: VkImg.img is the texture, .view its shader resource view, .chunk the rest. A
 * pipeline is a DxPipe, gVk's samplers are sampler states.
 *
 * The shaders are vk_spv.h's, compiled to Direct3D bytecode (dx_dxbc.h, tools/vk_shaders.py) and
 * looked up by their SPIR-V. Feature level 10.0 is enough for everything but MSAA.
 *
 * Differences from Vulkan:
 *   - Every call draws at once. The arena is ordinary memory, copied into buffers (Dx_Bind,
 *     Dx_Vertices).
 *   - Stencil masks are part of a state object, one per pipeline and compare mask, set at the next
 *     draw after Dx_Stencil.
 *   - Image layouts are only tracked for vk_core.h's checks.
 */
#if defined(RH_D3D) && defined(_WIN32)

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <SDL.h>
#include <SDL_syswm.h>

#include "vk_core.h"

#include <d3d11.h>
#include <dxgi1_5.h>

extern "C" {
#include "port/log.h"
}
#include "dx_core.h"
#include "vk_spv.h"
#include "dx_dxbc.h"

#define REL(p) \
    do { \
        if (p) { \
            (p)->Release(); \
            (p) = NULL; \
        } \
    } while (0)

struct DxImg {
    ID3D11Texture2D *tex, *staging;
    ID3D11Texture2D *aStage[2];  /* Dx_ImgReadAsync: one is filled while the other is read */
    int aW[2], aH[2], aCur;
    BOOL aFull[2];
    ID3D11ShaderResourceView *srv, *srvMip[VK_IMG_MIPS];
    ID3D11RenderTargetView *rtv;
    ID3D11DepthStencilView *dsv;
    u8 *read;
    size_t readCap;
};

#define DS_STATES 8
struct DxPipe {
    ID3D11VertexShader *vs;
    ID3D11PixelShader *ps;
    ID3D11InputLayout *layout;
    ID3D11BlendState *blend;
    ID3D11RasterizerState *raster;
    VkPipeDesc d;
    struct {
        u32 cmp;
        ID3D11DepthStencilState *st;
    } ds[DS_STATES];
    int nds;
};

#define ARENA_BYTES (32u << 20)
#define CB_SIZES 12

static struct {
    BOOL ready, inFrame, vsync, tearing, flip;
    SDL_Window *window;
    ID3D11Device *dev;
    ID3D11DeviceContext *ctx;
    IDXGISwapChain *swap;
    ID3D11RenderTargetView *backRtv;
    ID3D11Texture2D *backRead;
    u8 *frameRead;
    size_t frameReadCap;
    D3D_FEATURE_LEVEL level;
    u8 *arena;
    size_t arenaAt;
    struct {
        size_t size;
        ID3D11Buffer *buf;
    } cb[CB_SIZES];
    int ncb;
    ID3D11Buffer *vb[2];
    size_t vbCap[2];
    const DxPipe *pipe;
    u32 stRef, stCmp;
    BOOL dsDirty;
    ID3D11RenderTargetView *curRtv[2];
    ID3D11DepthStencilView *curDsv;
} D;

/* ==================================================================== */
/* The frame's memory                                                   */
/* ==================================================================== */

VkSpan Dx_Arena(VkDeviceSize size) {
    VkSpan sp;
    size_t n = ((size_t)size + 15) & ~(size_t)15;
    memset(&sp, 0, sizeof sp);
    if (!D.arena || n > ARENA_BYTES) return sp;
    if (D.arenaAt + n > ARENA_BYTES) D.arenaAt = 0; /* everything taken earlier has been copied */
    sp.off = D.arenaAt;
    sp.ptr = D.arena + D.arenaAt;
    D.arenaAt += n;
    return sp;
}

void Dx_Flush(BOOL wait) {
    (void)wait;
    if (D.ctx) D.ctx->Flush();
}

/* ==================================================================== */
/* Images                                                               */
/* ==================================================================== */

static DXGI_FORMAT Fmt(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8G8B8A8_UNORM: return DXGI_FORMAT_R8G8B8A8_UNORM;
    case VK_FORMAT_B8G8R8A8_UNORM: return DXGI_FORMAT_B8G8R8A8_UNORM;
    case VK_FORMAT_R8_UNORM: return DXGI_FORMAT_R8_UNORM;
    case VK_FORMAT_R16G16_UINT: return DXGI_FORMAT_R16G16_UINT;
    case VK_FORMAT_R16G16B16A16_UINT: return DXGI_FORMAT_R16G16B16A16_UINT;
    case VK_FORMAT_R16G16_SFLOAT: return DXGI_FORMAT_R16G16_FLOAT;
    case VK_FORMAT_D32_SFLOAT_S8_UINT: return DXGI_FORMAT_R32G8X24_TYPELESS;
    default: return DXGI_FORMAT_UNKNOWN;
    }
}

static int FmtBytes(VkFormat f) {
    switch (f) {
    case VK_FORMAT_R8_UNORM: return 1;
    case VK_FORMAT_R16G16B16A16_UINT: return 8;
    default: return 4;
    }
}

void Dx_ImgFree(VkImg *im) {
    DxImg *x = (DxImg *)im->chunk;
    int i;
    if (x) {
        if (D.ctx) { /* unbind it */
            ID3D11ShaderResourceView *none[8] = { NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL };
            D.ctx->PSSetShaderResources(0, 8, none);
        }
        for (i = 0; i < VK_IMG_MIPS; i++) REL(x->srvMip[i]);
        REL(x->srv);
        REL(x->rtv);
        REL(x->dsv);
        REL(x->staging);
        REL(x->aStage[0]);
        REL(x->aStage[1]);
        REL(x->tex);
        free(x->read);
        free(x);
    }
    memset(im, 0, sizeof *im);
}

BOOL Dx_ImgCreate(VkImg *im, VkFormat fmt, int w, int h, int mips, int samples, VkImageUsageFlags usage) {
    D3D11_TEXTURE2D_DESC td;
    DxImg *x;
    BOOL depth = fmt == VK_FORMAT_D32_SFLOAT_S8_UINT;
    int i;
    memset(im, 0, sizeof *im);
    if (!D.dev || Fmt(fmt) == DXGI_FORMAT_UNKNOWN) return FALSE;
    x = (DxImg *)calloc(1, sizeof *x);
    if (!x) return FALSE;
    memset(&td, 0, sizeof td);
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = (UINT)mips;
    td.ArraySize = 1;
    td.Format = Fmt(fmt);
    td.SampleDesc.Count = (UINT)samples;
    td.Usage = D3D11_USAGE_DEFAULT;
    if (usage & (VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_STORAGE_BIT)) td.BindFlags |= D3D11_BIND_SHADER_RESOURCE;
    if (usage & VK_IMAGE_USAGE_COLOR_ATTACHMENT_BIT) td.BindFlags |= D3D11_BIND_RENDER_TARGET;
    if (usage & VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT) td.BindFlags |= D3D11_BIND_DEPTH_STENCIL;
    if (mips > 1) {
        td.BindFlags |= D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE;
        td.MiscFlags |= D3D11_RESOURCE_MISC_GENERATE_MIPS;
    }
    im->chunk = x;
    if (FAILED(D.dev->CreateTexture2D(&td, NULL, &x->tex))) goto fail;
    if (td.BindFlags & D3D11_BIND_SHADER_RESOURCE) {
        D3D11_SHADER_RESOURCE_VIEW_DESC sd;
        memset(&sd, 0, sizeof sd);
        sd.Format = depth ? DXGI_FORMAT_R32_FLOAT_X8X24_TYPELESS : td.Format;
        if (samples > 1) {
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2DMS;
        } else {
            sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
            sd.Texture2D.MipLevels = (UINT)mips;
        }
        if (FAILED(D.dev->CreateShaderResourceView(x->tex, &sd, &x->srv))) goto fail;
        for (i = 0; mips > 1 && i < mips && i < VK_IMG_MIPS; i++) {
            sd.Texture2D.MostDetailedMip = (UINT)i;
            sd.Texture2D.MipLevels = 1;
            if (FAILED(D.dev->CreateShaderResourceView(x->tex, &sd, &x->srvMip[i]))) goto fail;
            im->mipView[i] = (VkImageView)x->srvMip[i];
        }
    }
    if (td.BindFlags & D3D11_BIND_RENDER_TARGET) {
        if (FAILED(D.dev->CreateRenderTargetView(x->tex, NULL, &x->rtv))) goto fail;
    }
    if (td.BindFlags & D3D11_BIND_DEPTH_STENCIL) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dd;
        memset(&dd, 0, sizeof dd);
        dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
        dd.ViewDimension = samples > 1 ? D3D11_DSV_DIMENSION_TEXTURE2DMS : D3D11_DSV_DIMENSION_TEXTURE2D;
        if (FAILED(D.dev->CreateDepthStencilView(x->tex, &dd, &x->dsv))) goto fail;
    }
    im->img = (VkImage)x->tex;
    im->view = (VkImageView)x->srv;
    if (depth) im->viewDepth = (VkImageView)x->srv;
    im->fmt = fmt;
    im->w = w;
    im->h = h;
    im->mips = mips;
    im->samples = samples;
    im->layout = VK_IMAGE_LAYOUT_UNDEFINED;
    return TRUE;
fail:
    Dx_ImgFree(im);
    return FALSE;
}

void Dx_ImgUpload(VkImg *im, const void *px, size_t bytes) {
    DxImg *x = (DxImg *)im->chunk;
    (void)bytes;
    if (!x) return;
    D.ctx->UpdateSubresource(x->tex, 0, NULL, px, (UINT)(im->w * FmtBytes(im->fmt)), 0);
    im->layout = VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL;
}

void Dx_ImgMips(VkImg *im) {
    DxImg *x = (DxImg *)im->chunk;
    if (x && x->srv && im->mips > 1) D.ctx->GenerateMips(x->srv);
}

/* Copies level 0 of `src` through the staging texture *st into *buf, with its rows packed. */
static const u8 *ReadBack(ID3D11Texture2D *src, ID3D11Texture2D **st, u8 **buf, size_t *cap, int w, int h, int bpp, DXGI_FORMAT fmt) {
    D3D11_MAPPED_SUBRESOURCE m;
    size_t need = (size_t)w * (size_t)h * (size_t)bpp;
    int y;
    if (!*st) {
        D3D11_TEXTURE2D_DESC td;
        memset(&td, 0, sizeof td);
        td.Width = (UINT)w;
        td.Height = (UINT)h;
        td.MipLevels = 1;
        td.ArraySize = 1;
        td.Format = fmt;
        td.SampleDesc.Count = 1;
        td.Usage = D3D11_USAGE_STAGING;
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
        if (FAILED(D.dev->CreateTexture2D(&td, NULL, st))) return NULL;
    }
    if (*cap < need) {
        free(*buf);
        *buf = (u8 *)malloc(need);
        *cap = *buf ? need : 0;
        if (!*buf) return NULL;
    }
    D.ctx->CopySubresourceRegion(*st, 0, 0, 0, 0, src, 0, NULL);
    if (FAILED(D.ctx->Map(*st, 0, D3D11_MAP_READ, 0, &m))) return NULL;
    for (y = 0; y < h; y++) memcpy(*buf + (size_t)y * (size_t)w * (size_t)bpp, (const u8 *)m.pData + (size_t)y * m.RowPitch, (size_t)w * (size_t)bpp);
    D.ctx->Unmap(*st, 0);
    return *buf;
}

/* A staging texture of this size in slot i. */
static BOOL AsyncStage(DxImg *x, int i, int w, int h, DXGI_FORMAT fmt) {
    D3D11_TEXTURE2D_DESC td;
    if (x->aStage[i] && x->aW[i] == w && x->aH[i] == h) return TRUE;
    REL(x->aStage[i]);
    x->aFull[i] = FALSE;
    memset(&td, 0, sizeof td);
    td.Width = (UINT)w;
    td.Height = (UINT)h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = fmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_STAGING;
    td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(D.dev->CreateTexture2D(&td, NULL, &x->aStage[i]))) return FALSE;
    x->aW[i] = w;
    x->aH[i] = h;
    return TRUE;
}

/* Level 0's bytes without waiting for the graphics chip: copies this frame's picture to one
 * staging texture and reads the one copied last frame, which the chip has long since finished.
 * Mapping the fresh copy instead would serialise the frame. NULL while nothing is ready. */
const u8 *Dx_ImgReadAsync(VkImg *im) {
    DxImg *x = (DxImg *)im->chunk;
    D3D11_MAPPED_SUBRESOURCE m;
    int w = im->w, h = im->h, bpp, cur, prev, y;
    size_t need;
    const u8 *out = NULL;
    if (!x || im->samples > 1) return NULL;
    bpp = FmtBytes(im->fmt);
    need = (size_t)w * (size_t)h * (size_t)bpp;
    cur = x->aCur;
    prev = cur ^ 1;
    if (!AsyncStage(x, cur, w, h, Fmt(im->fmt))) return NULL;
    if (x->readCap < need) {
        free(x->read);
        x->read = (u8 *)malloc(need);
        x->readCap = x->read ? need : 0;
        if (!x->read) return NULL;
    }
    D.ctx->CopySubresourceRegion(x->aStage[cur], 0, 0, 0, 0, x->tex, 0, NULL);
    x->aFull[cur] = TRUE;
    if (x->aFull[prev] && x->aW[prev] == w && x->aH[prev] == h &&
        SUCCEEDED(D.ctx->Map(x->aStage[prev], 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &m))) {
        for (y = 0; y < h; y++)
            memcpy(x->read + (size_t)y * (size_t)w * (size_t)bpp,
                   (const u8 *)m.pData + (size_t)y * m.RowPitch, (size_t)w * (size_t)bpp);
        D.ctx->Unmap(x->aStage[prev], 0);
        out = x->read;
    }
    x->aCur = prev;
    return out;
}

const u8 *Dx_ImgRead(VkImg *im) {
    DxImg *x = (DxImg *)im->chunk;
    if (!x || im->samples > 1) return NULL;
    return ReadBack(x->tex, &x->staging, &x->read, &x->readCap, im->w, im->h, FmtBytes(im->fmt), Fmt(im->fmt));
}

/* ==================================================================== */
/* Pipelines                                                            */
/* ==================================================================== */

static BOOL Code(const void *spv, size_t bytes, const unsigned char **code, unsigned *size) {
    size_t i;
    for (i = 0; i < sizeof kDxShaders / sizeof kDxShaders[0]; i++) {
        if (kDxShaders[i].spvSize != bytes || memcmp(kDxShaders[i].spv, spv, bytes) != 0) continue;
        if (kDxShaders[i].model > 40 && D.level < D3D_FEATURE_LEVEL_10_1) return FALSE;
        *code = kDxShaders[i].code;
        *size = kDxShaders[i].size;
        return TRUE;
    }
    return FALSE;
}

void Dx_PipeFree(VkPipe *p) {
    DxPipe *x = (DxPipe *)p->pipe;
    int i;
    if (x) {
        if (D.pipe == x) D.pipe = NULL;
        for (i = 0; i < x->nds; i++) REL(x->ds[i].st);
        REL(x->vs);
        REL(x->ps);
        REL(x->layout);
        REL(x->blend);
        REL(x->raster);
        free(x);
    }
    memset(p, 0, sizeof *p);
}

BOOL Dx_Pipe(VkPipe *out, const VkPipeDesc *d) {
    static const D3D11_INPUT_ELEMENT_DESC kIn[6] = {
        { "TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 1, DXGI_FORMAT_R32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 2, DXGI_FORMAT_R32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 3, DXGI_FORMAT_R32G32B32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 4, DXGI_FORMAT_R32G32_FLOAT, 0, 28, D3D11_INPUT_PER_VERTEX_DATA, 0 },
        { "TEXCOORD", 5, DXGI_FORMAT_R32G32_FLOAT, 1, 0, D3D11_INPUT_PER_VERTEX_DATA, 0 },
    };
    const unsigned char *vs = NULL, *ps = NULL;
    unsigned vsN = 0, psN = 0;
    D3D11_BLEND_DESC bd;
    D3D11_RASTERIZER_DESC rd;
    DxPipe *x;
    int i;
    memset(out, 0, sizeof *out);
    if (!D.dev || !Code(d->vs, d->vsBytes, &vs, &vsN) || !Code(d->fs, d->fsBytes, &ps, &psN)) return FALSE;
    x = (DxPipe *)calloc(1, sizeof *x);
    if (!x) return FALSE;
    x->d = *d;
    out->pipe = (VkPipeline)x;
    if (FAILED(D.dev->CreateVertexShader(vs, vsN, NULL, &x->vs)) || FAILED(D.dev->CreatePixelShader(ps, psN, NULL, &x->ps))) goto fail;
    if (d->polyVtx && FAILED(D.dev->CreateInputLayout(kIn, d->polyVtx == 2 ? 6 : 5, vs, vsN, &x->layout))) goto fail;
    memset(&bd, 0, sizeof bd);
    bd.IndependentBlendEnable = TRUE;
    for (i = 0; i < 2; i++) {
        D3D11_RENDER_TARGET_BLEND_DESC *b = &bd.RenderTarget[i];
        b->SrcBlend = b->SrcBlendAlpha = D3D11_BLEND_ONE;
        b->DestBlend = b->DestBlendAlpha = D3D11_BLEND_ZERO;
        b->BlendOp = b->BlendOpAlpha = D3D11_BLEND_OP_ADD;
        b->RenderTargetWriteMask = d->mask[i];
    }
    if (d->blend0) {
        D3D11_RENDER_TARGET_BLEND_DESC *b = &bd.RenderTarget[0];
        b->BlendEnable = TRUE;
        b->SrcBlend = D3D11_BLEND_SRC_ALPHA;
        b->DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
        b->SrcBlendAlpha = D3D11_BLEND_ONE;
        b->DestBlendAlpha = d->blend0 == 1 ? D3D11_BLEND_ONE : D3D11_BLEND_ZERO;
        b->BlendOpAlpha = d->blend0 == 1 ? D3D11_BLEND_OP_MAX : D3D11_BLEND_OP_ADD;
    }
    if (FAILED(D.dev->CreateBlendState(&bd, &x->blend))) goto fail;
    memset(&rd, 0, sizeof rd);
    rd.FillMode = d->wire ? D3D11_FILL_WIREFRAME : D3D11_FILL_SOLID;
    rd.CullMode = D3D11_CULL_NONE;
    rd.DepthClipEnable = TRUE;
    rd.MultisampleEnable = d->samples > 1;
    if (FAILED(D.dev->CreateRasterizerState(&rd, &x->raster))) goto fail;
    return TRUE;
fail:
    Dx_PipeFree(out);
    return FALSE;
}

/* The depth and stencil state of pipeline x with the compare mask `cmp`. */
static ID3D11DepthStencilState *DsState(DxPipe *x, u32 cmp) {
    D3D11_DEPTH_STENCIL_DESC dd;
    int i;
    if (!x->d.stencil) cmp = 0xFF;
    for (i = 0; i < x->nds; i++)
        if (x->ds[i].cmp == cmp) return x->ds[i].st;
    if (x->nds == DS_STATES) { /* full: drop the oldest */
        REL(x->ds[0].st);
        memmove(&x->ds[0], &x->ds[1], sizeof x->ds[0] * (DS_STATES - 1));
        x->nds--;
    }
    memset(&dd, 0, sizeof dd);
    dd.DepthEnable = x->d.depthTest && x->d.depth != VK_FORMAT_UNDEFINED;
    dd.DepthWriteMask = x->d.depthWrite ? D3D11_DEPTH_WRITE_MASK_ALL : D3D11_DEPTH_WRITE_MASK_ZERO;
    dd.DepthFunc = (D3D11_COMPARISON_FUNC)((int)x->d.depthOp + 1);
    dd.StencilEnable = x->d.stencil;
    dd.StencilReadMask = (UINT8)cmp;
    dd.StencilWriteMask = 0xFF;
    dd.FrontFace.StencilFailOp = D3D11_STENCIL_OP_KEEP;
    dd.FrontFace.StencilDepthFailOp = D3D11_STENCIL_OP_KEEP;
    dd.FrontFace.StencilPassOp = D3D11_STENCIL_OP_REPLACE;
    dd.FrontFace.StencilFunc = (D3D11_COMPARISON_FUNC)((int)x->d.stencilOp + 1);
    dd.BackFace = dd.FrontFace;
    x->ds[x->nds].cmp = cmp;
    x->ds[x->nds].st = NULL;
    if (FAILED(D.dev->CreateDepthStencilState(&dd, &x->ds[x->nds].st))) return NULL;
    return x->ds[x->nds++].st;
}

/* ==================================================================== */
/* Rendering                                                            */
/* ==================================================================== */

static void Targets(ID3D11RenderTargetView *c0, ID3D11RenderTargetView *c1, ID3D11DepthStencilView *ds, int w, int h) {
    ID3D11RenderTargetView *rt[2];
    D3D11_VIEWPORT vp;
    rt[0] = c0;
    rt[1] = c1;
    D.curRtv[0] = c0;
    D.curRtv[1] = c1;
    D.curDsv = ds;
    D.ctx->OMSetRenderTargets(2, rt, ds);
    vp.TopLeftX = vp.TopLeftY = 0.0f;
    vp.Width = (float)w;
    vp.Height = (float)h;
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    D.ctx->RSSetViewports(1, &vp);
}

void Dx_Begin(VkImg *c0, int level0, VkImg *c1, VkImg *ds, int w, int h) {
    (void)level0;
    if (c0) c0->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (c1) c1->layout = VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL;
    if (ds) ds->layout = VK_IMAGE_LAYOUT_DEPTH_STENCIL_ATTACHMENT_OPTIMAL;
    Targets(c0 ? ((DxImg *)c0->chunk)->rtv : NULL, c1 ? ((DxImg *)c1->chunk)->rtv : NULL, ds ? ((DxImg *)ds->chunk)->dsv : NULL, w, h);
}

void Dx_End(void) {
    /* Unbind the targets, so that they can be sampled. */
    ID3D11RenderTargetView *none[2] = { NULL, NULL };
    if (D.inFrame && D.curRtv[0] == D.backRtv) return; /* continue with the window's picture */
    D.ctx->OMSetRenderTargets(2, none, NULL);
    D.curRtv[0] = D.curRtv[1] = NULL;
    D.curDsv = NULL;
}

void Dx_ClearColor(int attachment, const float rgba[4]) {
    if (attachment >= 0 && attachment < 2 && D.curRtv[attachment]) D.ctx->ClearRenderTargetView(D.curRtv[attachment], rgba);
}

void Dx_ClearDs(BOOL depth, float d, BOOL stencil, u32 s) {
    if (D.curDsv) D.ctx->ClearDepthStencilView(D.curDsv, (depth ? D3D11_CLEAR_DEPTH : 0) | (stencil ? D3D11_CLEAR_STENCIL : 0), d, (UINT8)s);
}

static ID3D11Buffer *ConstBuf(size_t size) {
    D3D11_BUFFER_DESC bd;
    int i;
    size = (size + 15) & ~(size_t)15;
    for (i = 0; i < D.ncb; i++)
        if (D.cb[i].size == size) return D.cb[i].buf;
    if (D.ncb == CB_SIZES) return NULL;
    memset(&bd, 0, sizeof bd);
    bd.ByteWidth = (UINT)size;
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    D.cb[D.ncb].size = size;
    if (FAILED(D.dev->CreateBuffer(&bd, NULL, &D.cb[D.ncb].buf))) return NULL;
    return D.cb[D.ncb++].buf;
}

void Dx_Bind(const VkPipe *p, VkSpan ubo, size_t uboSize, const VkTexBind *tex, int ntex) {
    const DxPipe *x = (const DxPipe *)p->pipe;
    ID3D11ShaderResourceView *sv[8];
    ID3D11SamplerState *ss[8];
    int i;
    if (!x) return;
    if (D.pipe != x) {
        D.ctx->IASetInputLayout(x->layout);
        D.ctx->IASetPrimitiveTopology(x->d.polyVtx ? D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST : D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
        D.ctx->VSSetShader(x->vs, NULL, 0);
        D.ctx->PSSetShader(x->ps, NULL, 0);
        D.ctx->OMSetBlendState(x->blend, NULL, 0xFFFFFFFFu);
        D.ctx->RSSetState(x->raster);
        D.pipe = x;
        D.dsDirty = TRUE;
    }
    if (uboSize && ubo.ptr) {
        ID3D11Buffer *b = ConstBuf(uboSize);
        D3D11_MAPPED_SUBRESOURCE m;
        if (b && SUCCEEDED(D.ctx->Map(b, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
            memcpy(m.pData, ubo.ptr, uboSize);
            D.ctx->Unmap(b, 0);
            D.ctx->VSSetConstantBuffers(0, 1, &b);
            D.ctx->PSSetConstantBuffers(0, 1, &b);
        }
    }
    if (ntex > 7) ntex = 7;
    for (i = 0; i < ntex; i++) {
        sv[i] = (ID3D11ShaderResourceView *)tex[i].view;
        ss[i] = (ID3D11SamplerState *)tex[i].sampler;
    }
    if (ntex > 0) {
        D.ctx->PSSetShaderResources(1, (UINT)ntex, sv);
        D.ctx->PSSetSamplers(1, (UINT)ntex, ss);
    }
}

void Dx_Stencil(u32 ref, u32 cmp) {
    if (D.stRef != ref || D.stCmp != cmp) D.dsDirty = TRUE;
    D.stRef = ref;
    D.stCmp = cmp;
}

void Dx_Vertices(VkSpan a, size_t aBytes, const VkSpan *b, size_t bBytes) {
    const void *src[2];
    size_t bytes[2];
    UINT stride[2] = { 36, 8 }, off[2] = { 0, 0 };
    int i, n = b ? 2 : 1;
    src[0] = a.ptr;
    bytes[0] = aBytes;
    src[1] = b ? b->ptr : NULL;
    bytes[1] = bBytes;
    for (i = 0; i < n; i++) {
        D3D11_MAPPED_SUBRESOURCE m;
        if (!src[i] || !bytes[i]) return;
        if (D.vbCap[i] < bytes[i]) {
            D3D11_BUFFER_DESC bd;
            REL(D.vb[i]);
            memset(&bd, 0, sizeof bd);
            D.vbCap[i] = bytes[i] + bytes[i] / 2 + 65536;
            bd.ByteWidth = (UINT)D.vbCap[i];
            bd.Usage = D3D11_USAGE_DYNAMIC;
            bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
            bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
            if (FAILED(D.dev->CreateBuffer(&bd, NULL, &D.vb[i]))) {
                D.vbCap[i] = 0;
                return;
            }
        }
        if (FAILED(D.ctx->Map(D.vb[i], 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) return;
        memcpy(m.pData, src[i], bytes[i]);
        D.ctx->Unmap(D.vb[i], 0);
    }
    D.ctx->IASetVertexBuffers(0, (UINT)n, D.vb, stride, off);
}

void Dx_Draw(u32 count, u32 first) {
    if (!D.pipe) return;
    if (D.dsDirty) {
        D.ctx->OMSetDepthStencilState(DsState((DxPipe *)D.pipe, D.stCmp), D.stRef);
        D.dsDirty = FALSE;
    }
    D.ctx->Draw(count, first);
}

/* ==================================================================== */
/* The window's picture                                                 */
/* ==================================================================== */

static void BackFree(void) {
    REL(D.backRtv);
    REL(D.backRead);
}

static BOOL BackMake(void) {
    ID3D11Texture2D *bb = NULL;
    D3D11_TEXTURE2D_DESC td;
    if (FAILED(D.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb))) return FALSE;
    bb->GetDesc(&td);
    gVk.swapW = (int)td.Width;
    gVk.swapH = (int)td.Height;
    if (FAILED(D.dev->CreateRenderTargetView(bb, NULL, &D.backRtv))) {
        bb->Release();
        return FALSE;
    }
    bb->Release();
    return TRUE;
}

void Dx_SetVsync(BOOL vsync) {
    D.vsync = vsync;
}

BOOL Dx_FrameBegin(void) {
    static const float kBlack[4] = { 0.0f, 0.0f, 0.0f, 1.0f };
    int w = 0, h = 0;
    if (!D.ready || D.inFrame) return FALSE;
    SDL_GetWindowSizeInPixels(D.window, &w, &h);
    if (w <= 0 || h <= 0) return FALSE;
    if (w != gVk.swapW || h != gVk.swapH || !D.backRtv) {
        ID3D11RenderTargetView *none[2] = { NULL, NULL };
        D.ctx->OMSetRenderTargets(2, none, NULL);
        BackFree();
        D.ctx->Flush();
        if (FAILED(D.swap->ResizeBuffers(0, (UINT)w, (UINT)h, DXGI_FORMAT_UNKNOWN, D.tearing ? DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING : 0)) ||
            !BackMake())
            return FALSE;
    }
    Targets(D.backRtv, NULL, NULL, gVk.swapW, gVk.swapH);
    D.ctx->ClearRenderTargetView(D.backRtv, kBlack);
    D.inFrame = TRUE;
    return TRUE;
}

const u8 *Dx_FrameRead(int *w, int *h, BOOL *bgr) {
    ID3D11Texture2D *bb = NULL;
    const u8 *p;
    D3D11_TEXTURE2D_DESC td;
    if (!D.inFrame || FAILED(D.swap->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&bb))) return NULL;
    if (D.backRead) {
        D.backRead->GetDesc(&td);
        if ((int)td.Width != gVk.swapW || (int)td.Height != gVk.swapH) REL(D.backRead);
    }
    p = ReadBack(bb, &D.backRead, &D.frameRead, &D.frameReadCap, gVk.swapW, gVk.swapH, 4, DXGI_FORMAT_R8G8B8A8_UNORM);
    bb->Release();
    *w = gVk.swapW;
    *h = gVk.swapH;
    *bgr = FALSE;
    return p;
}

void Dx_FrameEnd(void) {
    HRESULT r;
    if (!D.inFrame) return;
    D.inFrame = FALSE;
    r = D.swap->Present(D.vsync ? 1 : 0, !D.vsync && D.tearing ? DXGI_PRESENT_ALLOW_TEARING : 0);
    if (r == DXGI_ERROR_DEVICE_REMOVED || r == DXGI_ERROR_DEVICE_RESET) Port_Log("Direct3D: the device was lost\n");
    D.curRtv[0] = D.curRtv[1] = NULL; /* a present unbinds the targets */
    D.curDsv = NULL;
    D.arenaAt = 0;
}

/* ==================================================================== */
/* Lifetime                                                             */
/* ==================================================================== */

static ID3D11SamplerState *Sampler(D3D11_FILTER f, D3D11_TEXTURE_ADDRESS_MODE u, D3D11_TEXTURE_ADDRESS_MODE v) {
    D3D11_SAMPLER_DESC sd;
    ID3D11SamplerState *s = NULL;
    memset(&sd, 0, sizeof sd);
    sd.Filter = f;
    sd.AddressU = u;
    sd.AddressV = v;
    sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sd.MaxLOD = 0.0f;
    D.dev->CreateSamplerState(&sd, &s);
    return s;
}

void Dx_Shutdown(void) {
    int i;
    if (D.ctx) {
        D.ctx->ClearState();
        D.ctx->Flush();
    }
    {
        ID3D11SamplerState *s;
        s = (ID3D11SamplerState *)gVk.nearest;
        REL(s);
        s = (ID3D11SamplerState *)gVk.linear;
        REL(s);
        for (i = 0; i < 9; i++) {
            s = (ID3D11SamplerState *)gVk.wrap[i];
            REL(s);
        }
    }
    for (i = 0; i < D.ncb; i++) REL(D.cb[i].buf);
    REL(D.vb[0]);
    REL(D.vb[1]);
    BackFree();
    REL(D.swap);
    REL(D.ctx);
    REL(D.dev);
    free(D.arena);
    free(D.frameRead);
    memset(&D, 0, sizeof D);
    memset(&gVk, 0, sizeof gVk);
}

BOOL Dx_Ready(void) {
    return D.ready;
}

BOOL Dx_Init(void *sdlWindow, BOOL vsync) {
    static const D3D_FEATURE_LEVEL kLevels[4] = { D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1,
                                                  D3D_FEATURE_LEVEL_10_0 };
    static const D3D11_TEXTURE_ADDRESS_MODE kWrap[3] = { D3D11_TEXTURE_ADDRESS_WRAP, D3D11_TEXTURE_ADDRESS_MIRROR,
                                                         D3D11_TEXTURE_ADDRESS_CLAMP };
    SDL_SysWMinfo wm;
    DXGI_SWAP_CHAIN_DESC sd;
    IDXGIDevice *xdev = NULL;
    IDXGIAdapter *ad = NULL;
    IDXGIFactory *fac = NULL;
    IDXGIFactory5 *fac5 = NULL;
    HRESULT r;
    HWND hwnd;
    UINT flags = 0;
    int i, w = 0, h = 0;
    memset(&D, 0, sizeof D);
    memset(&gVk, 0, sizeof gVk);
    D.window = (SDL_Window *)sdlWindow;
    D.vsync = vsync;
    SDL_VERSION(&wm.version);
    if (!SDL_GetWindowWMInfo(D.window, &wm) || wm.subsystem != SDL_SYSWM_WINDOWS) return FALSE;
    hwnd = wm.info.win.window;
    if (getenv("RH_D3DDEBUG")) flags |= D3D11_CREATE_DEVICE_DEBUG;
    r = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, kLevels, 4, D3D11_SDK_VERSION, &D.dev, &D.level, &D.ctx);
    if (r == E_INVALIDARG) /* the system does not support 11.1 */
        r = D3D11CreateDevice(NULL, D3D_DRIVER_TYPE_HARDWARE, NULL, flags, kLevels + 1, 3, D3D11_SDK_VERSION, &D.dev, &D.level, &D.ctx);
    if (FAILED(r)) {
        Port_Log("Direct3D: no device (%08lx)\n", (unsigned long)r);
        goto fail;
    }
    if (FAILED(D.dev->QueryInterface(__uuidof(IDXGIDevice), (void **)&xdev)) || FAILED(xdev->GetAdapter(&ad)) ||
        FAILED(ad->GetParent(__uuidof(IDXGIFactory), (void **)&fac)))
        goto fail;
    {
        DXGI_ADAPTER_DESC d;
        if (SUCCEEDED(ad->GetDesc(&d))) WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, gVk.name, (int)sizeof gVk.name - 1, NULL, NULL);
    }
    if (SUCCEEDED(fac->QueryInterface(__uuidof(IDXGIFactory5), (void **)&fac5))) {
        BOOL allow = FALSE;
        if (SUCCEEDED(fac5->CheckFeatureSupport(DXGI_FEATURE_PRESENT_ALLOW_TEARING, &allow, sizeof allow))) D.tearing = allow;
    }
    SDL_GetWindowSizeInPixels(D.window, &w, &h);
    /* Use the flip model if the system has it (Windows 10), otherwise the old one. */
    for (i = 0; i < 2 && !D.swap; i++) {
        memset(&sd, 0, sizeof sd);
        sd.BufferDesc.Width = (UINT)w;
        sd.BufferDesc.Height = (UINT)h;
        sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.SampleDesc.Count = 1;
        sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
        sd.BufferCount = i == 0 ? 2 : 1;
        sd.OutputWindow = hwnd;
        sd.Windowed = TRUE;
        sd.SwapEffect = i == 0 ? DXGI_SWAP_EFFECT_FLIP_DISCARD : DXGI_SWAP_EFFECT_DISCARD;
        if (i == 0 && D.tearing) sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_TEARING;
        if (i == 1) D.tearing = FALSE;
        if (FAILED(fac->CreateSwapChain(D.dev, &sd, &D.swap))) D.swap = NULL;
    }
    if (!D.swap) {
        Port_Log("Direct3D: no swap chain\n");
        goto fail;
    }
    fac->MakeWindowAssociation(hwnd, DXGI_MWA_NO_ALT_ENTER | DXGI_MWA_NO_WINDOW_CHANGES);
    if (!BackMake()) goto fail;
    D.arena = (u8 *)malloc(ARENA_BYTES);
    if (!D.arena) goto fail;
    gVk.nearest = (VkSampler)Sampler(D3D11_FILTER_MIN_MAG_MIP_POINT, kWrap[2], kWrap[2]);
    gVk.linear = (VkSampler)Sampler(D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, kWrap[2], kWrap[2]);
    for (i = 0; i < 9; i++) gVk.wrap[i] = (VkSampler)Sampler(D3D11_FILTER_MIN_MAG_LINEAR_MIP_POINT, kWrap[i / 3], kWrap[i % 3]);
    if (!gVk.nearest || !gVk.linear) goto fail;
    gVk.maxSamples = 1;
    if (D.level >= D3D_FEATURE_LEVEL_10_1) {
        int n;
        for (n = 2; n <= 8; n *= 2) {
            UINT q0 = 0, q1 = 0;
            if (SUCCEEDED(D.dev->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, (UINT)n, &q0)) && q0 > 0 &&
                SUCCEEDED(D.dev->CheckMultisampleQualityLevels(DXGI_FORMAT_D32_FLOAT_S8X24_UINT, (UINT)n, &q1)) && q1 > 0)
                gVk.maxSamples = n;
            else
                break;
        }
    }
    gVk.swapFmt = VK_FORMAT_R8G8B8A8_UNORM;
    gVk.nswap = 2;
    gVk.d3d = TRUE;
    gVk.d3dDevice = D.dev;
    gVk.d3dContext = D.ctx;
    D.ready = TRUE;
    Port_Log("Direct3D: %s, feature level %d.%d\n", gVk.name, (int)D.level >> 12, ((int)D.level >> 8) & 15);
    REL(fac5);
    REL(fac);
    REL(ad);
    REL(xdev);
    return TRUE;
fail:
    REL(fac5);
    REL(fac);
    REL(ad);
    REL(xdev);
    Dx_Shutdown();
    return FALSE;
}

#endif /* RH_D3D && _WIN32 */
