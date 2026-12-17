/*
 * The OpenGL renderer (gl_gpu.h): draws the DS 3D at its own resolution and blends it with the 2D
 * layers.
 *
 * The geometry engine (port/hw/gpu3d.c) hands over its list at line 214, and it is drawn at once,
 * while VRAM is still right. There are two frame targets, so one can be shown while the next is
 * drawn.
 *
 * A frame target:
 *   color  RGBA8: the color's 6-bit components over 63; alpha 0 (none) or (A + 1) / 32 for DS alpha
 *          A
 *   attr   RGBA8: the opaque polygon ID over 63, the fog flag, the edge flag (an opaque pixel)
 *   depth  32-bit float (the DS depth over 2^24), and an 8-bit stencil: bit 7 the pixel has alpha,
 *          bit 6 a translucent pixel, bits 0-5 its translucent polygon ID
 *
 * Opaque polygons come first, then the translucent ones. A translucent polygon takes up to three
 * passes: fragments of alpha 31 are drawn as opaque; over empty pixels the rest replace the color,
 * since the DS does not blend with those; elsewhere they blend. The stencil keeps a polygon off
 * translucent pixels of its own ID, as on the DS. Edge marking and fog are a pass over the finished
 * frame (kPostFs). With dual 3D the second list is drawn over the first with its own depth.
 *
 * MSAA: the lists go into a multisampled target (G.ms), and a resolve pass writes the color and a
 * coverage (cov). FXAA smooths colors times coverage. The compose shader uses the coverage to lay
 * the 3D over the 2D.
 *
 * FSR 1: the frame targets are smaller (FsrScale), then EASU scales them up and RCAS sharpens
 * (Fsr), with AMD's headers (port/third_party/fsr1). The 2D is not affected.
 *
 * The compose shader makes each screen from the 2D engines' records (hw.h, HW_REC_*) and the 3D.
 *
 * Textures are decoded to RGBA8 and redone when the hash of their texels or palette changes. They
 * are only hashed again when a VRAM page they read was written (hw_vram_dirty) or mapped elsewhere.
 * RH_GLTEXCHECK=1 always hashes and reports missed changes. The filter works as in gpu3d.c
 * (hw_tex_filter).
 *
 * Not emulated: shadow polygons (the game has none), and the far limit of the depth-equal test.
 */
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Buffers the 3D picture is read back through (Read3dDo). Two is enough for a frame of
 * slack; a third leaves the driver more room when it runs further ahead. */
#define RH_READ_BUFS 3


#include "fsr1_glsl.h"
#include "gl_api.h"
#include "gl_gpu.h"
#include "gpu_shared.h"
#include "hw.h"
#include "port/log.h"
#include "port/platform.h"
#include "port/port.h"
#ifdef RH_VULKAN
#include "vk_gpu.h"
#endif

#define SCR_W 256
#define SCR_H 192
#define MAX_SCALE 8

/* POLYGON_ATTR and DISP3DCNT bits (gpu3d.c) */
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
/* rendering registers, byte offsets from 0x04000320 */
#define RR_EDGE_COLOR 0x10
#define RR_ALPHA_REF 0x20
#define RR_CLEAR_COLOR 0x30
#define RR_CLEAR_DEPTH 0x34
#define RR_CLRIMAGE_OFS 0x36
#define RR_FOG_COLOR 0x38
#define RR_FOG_OFFSET 0x3C
#define RR_FOG_TABLE 0x40
#define RR_TOON_TABLE 0x60

/* ==================================================================== */
/* Shaders                                                              */
/* ==================================================================== */

static const char kPolyVs[] =
    "in vec2 aPos;  /* frame pixels, y down */\n"
    "in float aZ;   /* 24-bit z */\n"
    "in float aW;   /* clip w, 20.12 */\n"
    "in vec3 aCol;  /* 6-bit colour, 4 fraction bits */\n"
    "in vec2 aTc;   /* texture coordinates, 12.4 */\n"
    "uniform vec2 uSize;\n"
    "uniform vec2 uJitter; /* a temporal upscaler's (the Vulkan renderer): added, in pixels */\n"
    "out vec3 vCol;\n"
    "out vec2 vTc;\n"
    "out float vW;\n"
    "noperspective out float vZ;\n"
    "void main() {\n"
    "    float w = aW * (1.0 / 4096.0);\n"
    "    vec2 p = aPos + uJitter;\n"
    "    vec2 ndc = vec2(p.x / uSize.x * 2.0 - 1.0, 1.0 - p.y / uSize.y * 2.0);\n"
    "    gl_Position = vec4(ndc * w, 0.0, w);\n"
    "    vCol = aCol;\n"
    "    vTc = aTc;\n"
    "    vW = aW;\n"
    "    vZ = aZ;\n"
    "}\n";

static const char kPolyFs[] =
    "uniform sampler2D uTex;\n"
    "uniform int uTexFmt;    /* 0: untextured */\n"
    "uniform ivec2 uTexSize;\n"
    "uniform ivec4 uWrap;    /* repeat S, T, flip S, T */\n"
    "uniform int uFilter;\n"
    "uniform int uMode;      /* 0 modulate, 1 decal, 2 toon / highlight */\n"
    "uniform int uHighlight;\n"
    "uniform vec3 uToon[32];\n"
    "uniform float uPolyAlpha;\n"
    "uniform float uAlphaRef; /* -1: no alpha test */\n"
    "uniform int uPass;      /* 0: fragments of alpha 31 only, 1: the others only, 2: all */\n"
    "uniform int uWbuf;\n"
    "uniform float uDepthBias;\n"
    "uniform vec4 uAttr;\n"
    "in vec3 vCol;\n"
    "in vec2 vTc;\n"
    "in float vW;\n"
    "noperspective in float vZ;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "layout(location = 1) out vec4 oAttr;\n"
    "int wrapc(int c, int size, int rep, int flip) {\n"
    "    if (rep != 0) {\n"
    "        if (flip != 0 && (c & size) != 0) return (size - 1) - (c & (size - 1));\n"
    "        return c & (size - 1);\n"
    "    }\n"
    "    return clamp(c, 0, size - 1);\n"
    "}\n"
    "float exp6(float c5) { return c5 > 0.0 ? c5 * 2.0 + 1.0 : 0.0; }\n"
    "void main() {\n"
    "    vec3 v = clamp(floor(floor(vCol + 0.5) / 16.0), 0.0, 63.0);\n"
    "    vec3 c = v, h = vec3(0.0);\n"
    "    float a = uPolyAlpha;\n"
    "    bool hl = false;\n"
    "    if (uMode == 2) {\n"
    "        vec3 t = uToon[int(v.r) >> 1];\n"
    "        if (uHighlight != 0) { h = t; v = vec3(v.r); c = v; hl = true; }\n"
    "        else { v = t; c = t; }\n"
    "    }\n"
    "    if (uTexFmt != 0) {\n"
    "        vec4 t;\n"
    "        vec3 tc;\n"
    "        float ta;\n"
    "        if (uFilter != 0) {\n"
    "            /* bilinear as the software renderer's tex_bilinear: the four texels round the\n"
    "             * sample point, wrapped as the DS wraps, each color weighted by its weight\n"
    "             * times its alpha (a transparent or faint texel's color does not darken the\n"
    "             * edge); alpha the weighted one for A3I5 and A5I3, else opaque where half the\n"
    "             * weight or more is */\n"
    "            vec2 p = vTc / 16.0 - 0.5, f = fract(p);\n"
    "            ivec2 i0 = ivec2(floor(p));\n"
    "            vec3 cs = vec3(0.0);\n"
    "            float ws = 0.0;\n"
    "            for (int k = 0; k < 4; k++) {\n"
    "                ivec2 o = ivec2(k & 1, k >> 1);\n"
    "                float w = (o.x == 1 ? f.x : 1.0 - f.x) * (o.y == 1 ? f.y : 1.0 - f.y);\n"
    "                ivec2 st = i0 + o;\n"
    "                st.x = wrapc(st.x, uTexSize.x, uWrap.x, uWrap.z);\n"
    "                st.y = wrapc(st.y, uTexSize.y, uWrap.y, uWrap.w);\n"
    "                vec4 tk = texelFetch(uTex, st, 0);\n"
    "                float wk = w * round(tk.a * 31.0);\n"
    "                vec3 c5 = round(tk.rgb * 31.0);\n"
    "                cs += wk * vec3(exp6(c5.r), exp6(c5.g), exp6(c5.b));\n"
    "                ws += wk;\n"
    "            }\n"
    "            tc = ws > 0.0 ? floor(cs / ws + 0.5) : vec3(0.0);\n"
    "            ta = (uTexFmt == 1 || uTexFmt == 6) ? floor(ws + 0.5) : (ws >= 15.5 ? 31.0 : 0.0);\n"
    "        } else {\n"
    "            ivec2 st = ivec2(floor((vTc + 0.001) / 16.0));\n"
    "            st.x = wrapc(st.x, uTexSize.x, uWrap.x, uWrap.z);\n"
    "            st.y = wrapc(st.y, uTexSize.y, uWrap.y, uWrap.w);\n"
    "            t = texelFetch(uTex, st, 0);\n"
    "            vec3 c5 = round(t.rgb * 31.0);\n"
    "            tc = vec3(exp6(c5.r), exp6(c5.g), exp6(c5.b));\n"
    "            ta = round(t.a * 31.0);\n"
    "        }\n"
    "        if (uMode == 1) {\n"
    "            if (ta >= 31.0) c = tc;\n"
    "            else if (ta > 0.0) { float at = exp6(ta); c = floor((tc * at + v * (63.0 - at)) / 64.0); }\n"
    "        } else {\n"
    "            c = floor(((tc + 1.0) * (v + 1.0) - 1.0) / 64.0);\n"
    "            a = floor(((ta + 1.0) * (a + 1.0) - 1.0) / 32.0);\n"
    "        }\n"
    "    }\n"
    "    if (hl) c = clamp(c + h, 0.0, 63.0);\n"
    "    if (a < 1.0 || a <= uAlphaRef) discard;\n"
    "    if (uPass == 0 && a < 31.0) discard;\n"
    "    if (uPass == 1 && a >= 31.0) discard;\n"
    "    float d = uWbuf != 0 ? min(floor(vW), 16777215.0) : clamp(floor(vZ), 0.0, 16777215.0);\n"
    "    gl_FragDepth = max(d - uDepthBias, 0.0) / 16777216.0;\n"
    "    oColor = vec4(c / 63.0, (a + 1.0) / 32.0);\n"
    "    oAttr = uAttr;\n"
    "}\n";

/* A full-screen triangle strip of 4 vertices, no buffers */
static const char kQuadVs[] =
    "void main() {\n"
    "    vec2 c = vec2(gl_VertexID & 1, gl_VertexID >> 1);\n"
    "    gl_Position = vec4(c * 2.0 - 1.0, 0.0, 1.0);\n"
    "}\n";

/* The rear-plane bitmap (DISP3DCNT bit 14): colour and depth from texture slots 2 and 3 */
static const char kClearImageFs[] =
    "uniform usampler2D uImg;  /* 256x256: colour, depth */\n"
    "uniform ivec2 uOfs;\n"
    "uniform int uS;\n"
    "uniform int uH;           /* frame height in pixels */\n"
    "uniform ivec2 uOrigin;    /* a tv frame: the DS part stays where it is */\n"
    "uniform int uStencilPass;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "layout(location = 1) out vec4 oAttr;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    ivec2 q = ivec2(p.x / uS, (uH - 1 - p.y) / uS) - uOrigin + uOfs;\n"
    "    uvec2 v = texelFetch(uImg, q & 255, 0).rg;\n"
    "    if (uStencilPass != 0 && (v.x & 0x8000u) == 0u) discard;\n"
    "    uvec3 c = uvec3(v.x & 31u, (v.x >> 5) & 31u, (v.x >> 10) & 31u);\n"
    "    vec3 c6 = vec3(c.r > 0u ? c.r * 2u + 1u : 0u, c.g > 0u ? c.g * 2u + 1u : 0u, c.b > 0u ? c.b * 2u + 1u : 0u);\n"
    "    oColor = vec4(c6 / 63.0, (v.x & 0x8000u) != 0u ? 1.0 : 0.0);\n"
    "    oAttr = vec4(0.0, (v.y & 0x8000u) != 0u ? 1.0 : 0.0, 0.0, 0.0);\n"
    "    uint d = v.y & 0x7FFFu;\n"
    "    gl_FragDepth = float(d * 512u + ((d + 1u) >> 15) * 511u) / 16777216.0;\n"
    "}\n";

/* Sets stencil bit 7 where the kept colours have alpha (dual 3D's second layer). With MS defined
 * (MSAA) it reads sample uSample and is drawn once per sample. */
static const char kAlphaStencilFs[] =
    "#ifdef MS\n"
    "uniform sampler2DMS uColor;\n"
    "uniform int uSample;\n"
    "#define FETCH(t, q) texelFetch(t, q, uSample)\n"
    "#else\n"
    "uniform sampler2D uColor;\n"
    "#define FETCH(t, q) texelFetch(t, q, 0)\n"
    "#endif\n"
    "out vec4 oColor;\n"
    "void main() {\n"
    "    if (FETCH(uColor, ivec2(gl_FragCoord.xy)).a <= 0.0) discard;\n"
    "    oColor = vec4(0.0);\n"
    "}\n";

/* Edge marking and fog over a finished list (gpu3d.c, edge_mark and apply_fog). With MS defined it
 * works on sample uSample of each pixel and its neighbours. */
static const char kPostFs[] =
    "#ifdef MS\n"
    "uniform sampler2DMS uColor;\n"
    "uniform sampler2DMS uAttr;\n"
    "uniform sampler2DMS uDepth;\n"
    "uniform int uSample;\n"
    "#define FETCH(t, q) texelFetch(t, q, uSample)\n"
    "#else\n"
    "uniform sampler2D uColor;\n"
    "uniform sampler2D uAttr;\n"
    "uniform sampler2D uDepth;\n"
    "#define FETCH(t, q) texelFetch(t, q, 0)\n"
    "#endif\n"
    "uniform ivec2 uSize;\n"
    "uniform int uEdge;\n"
    "uniform int uFog;\n"
    "uniform int uS;\n"
    "uniform vec3 uEdgeColor[8];\n"
    "uniform int uClearId;\n"
    "uniform float uClearZ;\n"
    "uniform vec4 uFogColor;\n"
    "uniform int uFogOfs;\n"
    "uniform int uFogShift;\n"
    "uniform int uFogAlphaOnly;\n"
    "uniform int uFogTable[34];\n"
    "out vec4 oColor;\n"
    "int idAt(ivec2 q) { return int(round(FETCH(uAttr, q).r * 63.0)); }\n"
    "float zAt(ivec2 q) { return FETCH(uDepth, q).r * 16777216.0; }\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    vec4 c = FETCH(uColor, p);\n"
    "    vec4 at = FETCH(uAttr, p);\n"
    "    vec3 rgb = round(c.rgb * 63.0);\n"
    "    float a = c.a <= 0.0 ? 0.0 : round(c.a * 32.0) - 1.0;\n"
    "    float z = zAt(p);\n"
    "    if (uEdge != 0 && at.b > 0.5) {\n"
    "        int id = int(round(at.r * 63.0));\n"
    "        bool mark = false;\n"
    "        for (int k = 0; k < 4; k++) {\n"
    "            ivec2 q = p + uS * ivec2(k == 0 ? -1 : k == 1 ? 1 : 0, k == 2 ? -1 : k == 3 ? 1 : 0);\n"
    "            int nid;\n"
    "            float nz;\n"
    "            if (any(lessThan(q, ivec2(0))) || any(greaterThanEqual(q, uSize))) { nid = uClearId; nz = uClearZ; }\n"
    "            else { nid = idAt(q); nz = zAt(q); }\n"
    "            if (nid != id && z < nz) mark = true;\n"
    "        }\n"
    "        if (mark) rgb = uEdgeColor[id >> 3];\n"
    "    }\n"
    "    if (uFog != 0 && at.g > 0.5) {\n"
    "        uint zi = uint(z), ofs = uint(uFogOfs), n, frac;\n"
    "        if (zi < ofs) { n = 0u; frac = 0u; }\n"
    "        else {\n"
    "            uint zz = (zi - ofs) >> 2;\n"
    "            if (zz >= ((32u << 17) >> uint(uFogShift))) { n = 32u; frac = 0u; }\n"
    "            else { zz <<= uint(uFogShift); n = zz >> 17; frac = zz & 0x1FFFFu; }\n"
    "        }\n"
    "        int d = int((uint(uFogTable[n]) * (0x20000u - frac) + uint(uFogTable[n + 1u]) * frac) >> 17);\n"
    "        if (d >= 127) d = 128;\n"
    "        float fd = float(d);\n"
    "        if (uFogAlphaOnly == 0) rgb = floor((uFogColor.rgb * fd + rgb * (128.0 - fd)) / 128.0);\n"
    "        a = floor((uFogColor.a * fd + a * (128.0 - fd)) / 128.0);\n"
    "    }\n"
    "    oColor = vec4(rgb / 63.0, a > 0.0 ? (a + 1.0) / 32.0 : 0.0);\n"
    "}\n";

/* MSAA: resolves the multisampled picture into the frame target. Colour and DS alpha are the means
 * over the samples that have alpha. The coverage (attachment 1) is their share of all samples. */
static const char kResolveFs[] =
    "uniform sampler2DMS uColor;\n"
    "uniform int uN;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "layout(location = 1) out vec4 oCov;\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    vec3 cs = vec3(0.0);\n"
    "    float as = 0.0, n = 0.0;\n"
    "    for (int i = 0; i < uN; i++) {\n"
    "        vec4 c = texelFetch(uColor, p, i);\n"
    "        if (c.a > 0.0) { cs += c.rgb; as += round(c.a * 32.0) - 1.0; n += 1.0; }\n"
    "    }\n"
    "    if (n == 0.0) { oColor = vec4(0.0); oCov = vec4(0.0); return; }\n"
    "    oColor = vec4(cs / n, (floor(as / n + 0.5) + 1.0) / 32.0);\n"
    "    oCov = vec4(n / float(uN));\n"
    "}\n";

/* FXAA (after Lottes' FXAA 3.11, quality) over the 3D only. Works on colors times coverage, so
 * an edge against an empty pixel is smoothed too. A pixel keeps its DS alpha, or takes its
 * neighbours' largest if it had none. */
static const char kFxaaFs[] =
    "uniform sampler2D uColor;\n"
    "uniform sampler2D uCov;\n"
    "uniform int uHaveCov;\n"
    "uniform ivec2 uSize;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "layout(location = 1) out vec4 oCov;\n"
    "vec4 P(ivec2 q) {\n"
    "    q = clamp(q, ivec2(0), uSize - 1);\n"
    "    vec4 c = texelFetch(uColor, q, 0);\n"
    "    float k = uHaveCov != 0 ? texelFetch(uCov, q, 0).r : (c.a > 0.0 ? 1.0 : 0.0);\n"
    "    return vec4(c.rgb * k, k);\n"
    "}\n"
    /* bilinear, x in pixels (centres at .5) */
    "vec4 B(vec2 x) {\n"
    "    vec2 p = x - 0.5, f = fract(p);\n"
    "    ivec2 i = ivec2(floor(p));\n"
    "    return mix(mix(P(i), P(i + ivec2(1, 0)), f.x), mix(P(i + ivec2(0, 1)), P(i + ivec2(1, 1)), f.x), f.y);\n"
    "}\n"
    "float L(vec4 p) { return dot(p.rgb, vec3(0.299, 0.587, 0.114)) * 0.7 + p.a * 0.3; }\n"
    "const float kStep[12] = float[12](1.0, 1.0, 1.0, 1.0, 1.0, 1.5, 2.0, 2.0, 2.0, 2.0, 4.0, 8.0);\n"
    "void main() {\n"
    "    ivec2 ip = ivec2(gl_FragCoord.xy);\n"
    "    vec2 pos = vec2(ip) + 0.5;\n"
    "    vec4 cM = P(ip), res = cM;\n"
    "    float lM = L(cM), lN = L(P(ip + ivec2(0, 1))), lS = L(P(ip + ivec2(0, -1)));\n"
    "    float lE = L(P(ip + ivec2(1, 0))), lW = L(P(ip + ivec2(-1, 0)));\n"
    "    float lMax = max(lM, max(max(lN, lS), max(lE, lW))), lMin = min(lM, min(min(lN, lS), min(lE, lW)));\n"
    "    float range = lMax - lMin;\n"
    "    if (range >= max(0.0312, lMax * 0.125)) {\n"
    "        float lNW = L(P(ip + ivec2(-1, 1))), lNE = L(P(ip + ivec2(1, 1)));\n"
    "        float lSW = L(P(ip + ivec2(-1, -1))), lSE = L(P(ip + ivec2(1, -1)));\n"
    "        float subA = (2.0 * (lN + lS + lE + lW) + (lNW + lNE + lSW + lSE)) / 12.0;\n"
    "        float sub = smoothstep(0.0, 1.0, clamp(abs(subA - lM) / range, 0.0, 1.0));\n"
    "        sub = sub * sub * 0.75;\n"
    "        float eH = abs(0.25 * lNW - 0.5 * lN + 0.25 * lNE) + abs(0.5 * lW - lM + 0.5 * lE) +\n"
    "                   abs(0.25 * lSW - 0.5 * lS + 0.25 * lSE);\n"
    "        float eV = abs(0.25 * lNW - 0.5 * lW + 0.25 * lSW) + abs(0.5 * lN - lM + 0.5 * lS) +\n"
    "                   abs(0.25 * lNE - 0.5 * lE + 0.25 * lSE);\n"
    "        bool horz = eH >= eV;\n"
    "        float l1 = horz ? lS : lW, l2 = horz ? lN : lE;\n"
    "        float g1 = l1 - lM, g2 = l2 - lM;\n"
    "        bool neg = abs(g1) >= abs(g2);\n"
    "        float gScaled = 0.25 * max(abs(g1), abs(g2));\n"
    "        float stepLen = neg ? -1.0 : 1.0;\n"
    "        float lAvg = 0.5 * ((neg ? l1 : l2) + lM);\n"
    "        vec2 c = pos + (horz ? vec2(0.0, stepLen * 0.5) : vec2(stepLen * 0.5, 0.0));\n"
    "        vec2 off = horz ? vec2(1.0, 0.0) : vec2(0.0, 1.0);\n"
    "        vec2 p1 = c - off, p2 = c + off;\n"
    "        float e1 = L(B(p1)) - lAvg, e2 = L(B(p2)) - lAvg;\n"
    "        bool d1 = abs(e1) >= gScaled, d2 = abs(e2) >= gScaled;\n"
    "        for (int i = 0; i < 12 && !(d1 && d2); i++) {\n"
    "            if (!d1) { p1 -= off * kStep[i]; e1 = L(B(p1)) - lAvg; d1 = abs(e1) >= gScaled; }\n"
    "            if (!d2) { p2 += off * kStep[i]; e2 = L(B(p2)) - lAvg; d2 = abs(e2) >= gScaled; }\n"
    "        }\n"
    "        float dist1 = horz ? pos.x - p1.x : pos.y - p1.y, dist2 = horz ? p2.x - pos.x : p2.y - pos.y;\n"
    "        bool dir1 = dist1 < dist2;\n"
    "        float pixOff = 0.5 - min(dist1, dist2) / (dist1 + dist2);\n"
    "        bool good = ((dir1 ? e1 : e2) < 0.0) != (lM < lAvg);\n"
    "        float fo = max(good ? pixOff : 0.0, sub);\n"
    "        res = B(pos + (horz ? vec2(0.0, fo * stepLen) : vec2(fo * stepLen, 0.0)));\n"
    "    }\n"
    "    float a = texelFetch(uColor, ip, 0).a;\n"
    "    if (a <= 0.0) {\n"
    "        for (int k = 0; k < 4; k++) {\n"
    "            ivec2 q = clamp(ip + ivec2(k == 0 ? -1 : k == 1 ? 1 : 0, k == 2 ? -1 : k == 3 ? 1 : 0), ivec2(0), uSize - 1);\n"
    "            a = max(a, texelFetch(uColor, q, 0).a);\n"
    "        }\n"
    "    }\n"
    "    if (res.a <= 0.0) { oColor = vec4(0.0); oCov = vec4(0.0); return; }\n"
    "    oColor = vec4(res.rgb / res.a, a);\n"
    "    oCov = vec4(res.a);\n"
    "}\n";

/* FSR 1 (port/third_party/fsr1, as text in fsr1_glsl.h). A shader is kFsrHead, ffx_a.h, the
 * pass's callbacks, ffx_fsr1.h and its main. The headers want GLSL 4.5; in 3.3 they need
 * ARB_gpu_shader5, and without it FSR 1 is off. Gathers are replaced by four texel fetches. Both
 * passes work on colors times coverage, so the 3D's edge against the 2D counts as an edge. */
static const char kFsrHead[] =
    "#extension GL_ARB_gpu_shader5 : enable\n"
    "#extension GL_ARB_shading_language_packing : enable\n"
    "#define A_GPU 1\n"
    "#define A_GLSL 1\n"
    "#define A_SKIP_EXT 1\n";

/* EASU: scales up the picture of uSize. The coverage goes through the filter in a second run, only
 * where the nearest four pixels are not all fully covered. */
static const char kEasuPre[] =
    "#define FSR_EASU_F 1\n"
    "uniform sampler2D uColor;\n"
    "uniform sampler2D uCov;\n"
    "uniform int uHaveCov;\n"
    "uniform ivec2 uSize;\n"
    "uniform vec4 uCon0, uCon1, uCon2, uCon3;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "layout(location = 1) out vec4 oCov;\n"
    "bool gCov;\n"
    "vec4 P(ivec2 q) {\n"
    "    q = clamp(q, ivec2(0), uSize - 1);\n"
    "    vec4 c = texelFetch(uColor, q, 0);\n"
    "    float k = uHaveCov != 0 ? texelFetch(uCov, q, 0).r : (c.a > 0.0 ? 1.0 : 0.0);\n"
    "    return vec4(c.rgb * k, k);\n"
    "}\n"
    /* textureGather at p (a corner between four texels): x (0,1), y (1,1), z (1,0), w (0,0) */
    "vec4 G4(vec2 p, int ch) {\n"
    "    ivec2 i = ivec2(floor(p * vec2(uSize) - 0.5));\n"
    "    if (gCov) ch = 3;\n"
    "    return vec4(P(i + ivec2(0, 1))[ch], P(i + ivec2(1, 1))[ch], P(i + ivec2(1, 0))[ch], P(i)[ch]);\n"
    "}\n"
    "vec4 FsrEasuRF(vec2 p) { return G4(p, 0); }\n"
    "vec4 FsrEasuGF(vec2 p) { return G4(p, 1); }\n"
    "vec4 FsrEasuBF(vec2 p) { return G4(p, 2); }\n";

static const char kEasuMain[] =
    "void main() {\n"
    "    uvec2 ip = uvec2(gl_FragCoord.xy);\n"
    "    uvec4 c0 = floatBitsToUint(uCon0), c1 = floatBitsToUint(uCon1), c2 = floatBitsToUint(uCon2),\n"
    "          c3 = floatBitsToUint(uCon3);\n"
    /* the four source pixels around this one */
    "    vec2 sp = vec2(ip) * uCon0.xy + uCon0.zw;\n"
    "    ivec2 f = ivec2(floor(sp));\n"
    "    float k0 = P(f).a, k1 = P(f + ivec2(1, 0)).a, k2 = P(f + ivec2(0, 1)).a, k3 = P(f + ivec2(1, 1)).a;\n"
    "    float kmax = max(max(k0, k1), max(k2, k3)), kmin = min(min(k0, k1), min(k2, k3));\n"
    "    if (kmax <= 0.0) { oColor = vec4(0.0); oCov = vec4(0.0); return; }\n"
    "    vec3 c, kk;\n"
    "    float k = 1.0;\n"
    "    gCov = false;\n"
    "    FsrEasuF(c, ip, c0, c1, c2, c3);\n"
    "    if (kmin < 0.999) {\n"
    "        gCov = true;\n"
    "        FsrEasuF(kk, ip, c0, c1, c2, c3);\n"
    "        k = clamp(kk.r, 0.0, 1.0);\n"
    "    }\n"
    "    if (k <= 0.004) { oColor = vec4(0.0); oCov = vec4(0.0); return; }\n"
    /* the DS alpha: the nearest pixel's, or its neighbours' largest if it has none */
    "    ivec2 n = clamp(ivec2(floor(sp + 0.5)), ivec2(0), uSize - 1);\n"
    "    float a = texelFetch(uColor, n, 0).a;\n"
    "    if (a <= 0.0) {\n"
    "        for (int j = 0; j < 4; j++) {\n"
    "            ivec2 q = clamp(f + ivec2(j & 1, j >> 1), ivec2(0), uSize - 1);\n"
    "            a = max(a, texelFetch(uColor, q, 0).a);\n"
    "        }\n"
    "    }\n"
    "    oColor = vec4(clamp(c / k, 0.0, 1.0), a);\n"
    "    oCov = vec4(k);\n"
    "}\n";

/* RCAS: sharpens EASU's picture. Coverage and DS alpha stay. */
static const char kRcasPre[] =
    "#define FSR_RCAS_F 1\n"
    "uniform sampler2D uColor;\n"
    "uniform sampler2D uCov;\n"
    "uniform ivec2 uSize;\n"
    "uniform vec4 uCon;\n"
    "layout(location = 0) out vec4 oColor;\n"
    "vec4 FsrRcasLoadF(ivec2 p) {\n"
    "    p = clamp(p, ivec2(0), uSize - 1);\n"
    "    float k = texelFetch(uCov, p, 0).r;\n"
    "    return vec4(texelFetch(uColor, p, 0).rgb * k, k);\n"
    "}\n"
    "void FsrRcasInputF(inout float r, inout float g, inout float b) {}\n";

static const char kRcasMain[] =
    "void main() {\n"
    "    ivec2 ip = ivec2(gl_FragCoord.xy);\n"
    "    float k = texelFetch(uCov, ip, 0).r, a = texelFetch(uColor, ip, 0).a;\n"
    "    if (k <= 0.0) { oColor = vec4(0.0); return; }\n"
    "    float r, g, b;\n"
    "    FsrRcasF(r, g, b, uvec2(ip), floatBitsToUint(uCon));\n"
    "    oColor = vec4(clamp(vec3(r, g, b) / k, 0.0, 1.0), a);\n"
    "}\n";

/* A screen's final picture, from the 2D records and the 3D picture (hw.h, HW_REC_*) */
static const char kComposeFs[] =
    "uniform usampler2D uRec;\n"
    "uniform sampler2D u3d;\n"
    "uniform int uN;          /* output pixels per record pixel */\n"
    "uniform ivec2 uRecSize;\n"
    "uniform int uHave3d;\n"
    "uniform int uValidW;     /* the 2D line's width: the 3D pixel's x is under it */\n"
    "uniform ivec2 uOff;      /* record pixel to 3D frame pixel */\n"
    "uniform ivec2 u3dBase;   /* the 3D frame in DS or tv pixels */\n"
    "uniform int u3dS;        /* 3D target pixels per frame pixel */\n"
    "uniform sampler2D u3dCov; /* anti-aliasing: the 3D pixel's coverage */\n"
    "uniform int uCov;        /* u3dCov is there (MSAA or FXAA): the picture smoothed, in 8 bits */\n"
    "out vec4 oColor;\n"
    "int brighten(int c, int evy) {\n"
    "    ivec3 v = ivec3(c & 31, (c >> 5) & 31, (c >> 10) & 31);\n"
    "    v += ((31 - v) * evy) >> 4;\n"
    "    return v.r | (v.g << 5) | (v.b << 10);\n"
    "}\n"
    "int darken(int c, int evy) {\n"
    "    ivec3 v = ivec3(c & 31, (c >> 5) & 31, (c >> 10) & 31);\n"
    "    v -= (v * evy) >> 4;\n"
    "    return v.r | (v.g << 5) | (v.b << 10);\n"
    "}\n"
    "int blend(int a, int b, int ea, int eb) {\n"
    "    ivec3 x = ivec3(a & 31, (a >> 5) & 31, (a >> 10) & 31), y = ivec3(b & 31, (b >> 5) & 31, (b >> 10) & 31);\n"
    "    ivec3 v = min((x * ea + y * eb) >> 4, ivec3(31));\n"
    "    return v.r | (v.g << 5) | (v.b << 10);\n"
    "}\n"
    "int blend3d(int a, int b, int alpha) {\n"
    "    ivec3 x = ivec3(a & 31, (a >> 5) & 31, (a >> 10) & 31), y = ivec3(b & 31, (b >> 5) & 31, (b >> 10) & 31);\n"
    "    ivec3 v = (x * (alpha + 1) + y * (31 - alpha)) >> 5;\n"
    "    return v.r | (v.g << 5) | (v.b << 10);\n"
    "}\n"
    "void main() {\n"
    "    ivec2 p = ivec2(gl_FragCoord.xy);\n"
    "    int yd = uRecSize.y * uN - 1 - p.y;\n"
    "    ivec2 q = ivec2(p.x / uN, yd / uN);\n"
    "    uvec4 r = texelFetch(uRec, q, 0);\n"
    "    int c = int(r.x & 0x7FFFu), c0 = c;\n"
    "    float k = 0.0;     /* anti-aliasing: the 3D pixel's coverage */\n"
    "    vec3 fr = vec3(0.0); /* and the fraction of its colour below 5 bits */\n"
    "    if ((r.x & 0x8000u) != 0u && uHave3d != 0) {\n"
    "        int sx = int(r.w >> 7u) | (int((r.z >> 13u) & 1u) << 9);\n"
    "        ivec2 f = ivec2(sx, q.y) + uOff;\n"
    "        if (sx < uValidW && all(greaterThanEqual(f, ivec2(0))) && all(lessThan(f, u3dBase))) {\n"
    "            int hx = f.x * u3dS + (p.x - q.x * uN) * u3dS / uN;\n"
    "            int hy = f.y * u3dS + (yd - q.y * uN) * u3dS / uN;\n"
    "            ivec2 tp = ivec2(hx, u3dBase.y * u3dS - 1 - hy);\n"
    "            vec4 t = texelFetch(u3d, tp, 0);\n"
    "            int a = t.a <= 0.0 ? 0 : clamp(int(round(t.a * 32.0)) - 1, 0, 31);\n"
    "            if (a != 0) {\n"
    "                ivec3 c6 = ivec3(round(t.rgb * 63.0));\n"
    "                int c3 = (c6.r >> 1) | ((c6.g >> 1) << 5) | ((c6.b >> 1) << 10);\n"
    "                int kind = int(r.z & 7u), ka = int((r.z >> 3u) & 31u), kb = int((r.z >> 8u) & 31u);\n"
    "                int cb = int(r.y & 0x7FFFu), res = c3;\n"
    "                if (kind == 1) res = blend3d(c3, cb, a);\n"
    "                else if (kind == 2) res = brighten(c3, ka);\n"
    "                else if (kind == 3) res = darken(c3, ka);\n"
    "                else if (kind == 4) res = blend(cb, c3, ka, kb);\n"
    "                else if (kind == 5) res = cb;\n"
    "                int bm = int(r.w & 3u), bf = int((r.w >> 2u) & 31u);\n"
    "                if (bf != 0 && bm == 1) res = brighten(res, bf);\n"
    "                else if (bf != 0 && bm == 2) res = darken(res, bf);\n"
    "                c = res;\n"
    "                if (uCov != 0) {\n"
    "                    k = texelFetch(u3dCov, tp, 0).r;\n"
    /* a 5-bit colour c is 2c + 1 in 6 bits; fr keeps the fraction of a colour in between */
    "                    vec3 c5 = max((t.rgb * 63.0 - 1.0) * 0.5, 0.0) - vec3(c6 >> 1);\n"
    "                    float w = bf != 0 ? 0.0 : kind == 0 ? 1.0 : kind == 1 ? float(a + 1) / 32.0 : 0.0;\n"
    "                    fr = clamp(c5, -1.0, 1.0) * w;\n"
    "                }\n"
    "            }\n"
    "        }\n"
    "    }\n"
    "    ivec3 v = ivec3(c & 31, (c >> 5) & 31, (c >> 10) & 31);\n"
    "    if (uCov != 0 && k > 0.0) {\n"
    "        vec3 v0 = vec3(c0 & 31, (c0 >> 5) & 31, (c0 >> 10) & 31);\n"
    "        oColor = vec4(mix(v0, clamp(vec3(v) + fr, 0.0, 31.0), k) / 31.0, 1.0);\n"
    "        return;\n"
    "    }\n"
    /* 5 bits to 8 as SDL's software presenter expands them (v * 255 / 31, rounded down) */
    "    oColor = vec4(vec3(v * 255 / 31) / 255.0, 1.0);\n"
    "}\n";

/* ==================================================================== */
/* State                                                                */
/* ==================================================================== */

/* A frame target, or with samples > 1 the multisampled one that MSAA draws the lists into (G.ms),
 * which both frame targets share */
typedef struct Target {
    GLuint fbo, postFbo, dsFbo; /* dsFbo: depth and stencil only */
    GLuint color[2]; /* color[cur] is the picture, the other one the post pass's output */
    int cur;
    GLuint attr, depth;
    GLuint cov[2];   /* R8, along with color[]: the coverage MSAA and FXAA leave (frame targets) */
    BOOL covValid;   /* cov[cur] belongs to this frame */
    int samples;     /* 1, or MSAA's count: the textures are GL_TEXTURE_2D_MULTISAMPLE */
    int W, H;        /* in pixels: base x S */
    int baseW, baseH;
    int S;
    u32 serial, tv;
    BOOL valid;
    /* FSR 1: the picture at scale upS, EASU's in up[0] and upCov, RCAS's in up[1] */
    GLuint upFbo, up[2], upCov;
    int upW, upH, upS;
    BOOL upValid;    /* up[1] and upCov belong to this frame */
} Target;

typedef struct PostUniforms {
    GLint color, attr, depth, size, edge, fog, s, edgeColor, clearId, clearZ, fogColor, fogOfs, fogShift,
        fogAlphaOnly, fogTable, sample;
} PostUniforms;

static struct {
    BOOL ready;       /* the GL objects exist */
    BOOL on;          /* hw_accel set */
    int scale;        /* internal scale in use */
    int filter;       /* PORT_TEXFILTER_* */
    int msaa;         /* PortConfig.msaa: samples asked for (0 or 1: off) */
    BOOL fxaa;        /* PortConfig.fxaa */
    int fsr;          /* PortConfig.fsr */
    GLuint easuProg, rcasProg; /* 0: FSR 1's shaders did not compile */
    int maxSamples;   /* most samples both the colour and the depth textures support */
    GLuint polyProg, clearProg, stencilProg, postProg, composeProg;
    GLuint stencilMsProg, postMsProg, resolveProg, fxaaProg;
    Target ms;        /* MSAA's multisampled target */
    GLuint vao, vbo, emptyVao;
    size_t vboSize;
    GLuint samplers[9]; /* linear, by wrap S x wrap T (repeat, mirrored, clamp) */
    GLuint clearImg;
    Target tgt[2];
    Target ip;        /* a frame in between (hw_interp, render3d_ip) */
    BOOL ipOn;        /* ip is shown in place of tgt[] */
    GLuint readFbo, readTex;
    int readW, readH;
    GLuint readPbo[RH_READ_BUFS]; /* the 3D picture is collected a frame later (Read3dDo) */
    BOOL readPboFull[RH_READ_BUFS];
    int readCur;
    /* compose */
    GLuint recTex[3];
    int recW[3], recH[3];
    GLuint outFbo, outTex[3];
    int outW[3], outH[3];
    /* uniforms */
    struct {
        GLint size, tex, texFmt, texSize, wrap, filter, mode, highlight, toon, polyAlpha, alphaRef, pass, wbuf,
            depthBias, attr;
    } up;
    PostUniforms pp, ppm; /* for postProg and postMsProg */
    struct {
        GLint rec, tex3d, n, recSize, have3d, validW, off, base3d, s3d, cov, haveCov;
    } cp;
    struct {
        GLint img, ofs, s, h, origin, stencilPass;
    } ci;
    struct {
        GLint color, n;
    } rs;
    struct {
        GLint color, cov, haveCov, size;
    } fx;
    struct {
        GLint color, cov, haveCov, size, con[4];
    } ea;
    struct {
        GLint color, cov, size, con;
    } rc;
    GLint stColor, stmColor, stmSample;
} G;

/* ==================================================================== */
/* Helpers                                                              */
/* ==================================================================== */

static u32 Rr32(const u32 *rr, u32 ofs) { return rr[ofs >> 2]; }
static u32 Rr16(const u32 *rr, u32 ofs) { return (rr[ofs >> 2] >> ((ofs & 2) * 8)) & 0xFFFF; }
static u32 Rr8(const u32 *rr, u32 ofs) { return (rr[ofs >> 2] >> ((ofs & 3) * 8)) & 0xFF; }
static int Exp6(int c5) { return c5 ? (c5 << 1) | 1 : 0; }
static u32 ExpandDepth(u32 v) {
    v &= 0x7FFF;
    return v * 0x200 + ((v + 1) >> 15) * 0x1FF;
}

static GLuint NewTex(GLenum ifmt, int w, int h, GLenum fmt, GLenum type) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexImage2D(GL_TEXTURE_2D, 0, (GLint)ifmt, w, h, 0, fmt, type, NULL);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    return t;
}

/* ==================================================================== */
/* Frame targets                                                        */
/* ==================================================================== */

static void TargetFree(Target *t) {
    if (t->fbo) glDeleteFramebuffers(1, &t->fbo);
    if (t->postFbo) glDeleteFramebuffers(1, &t->postFbo);
    if (t->dsFbo) glDeleteFramebuffers(1, &t->dsFbo);
    if (t->color[0]) glDeleteTextures(2, t->color);
    if (t->attr) glDeleteTextures(1, &t->attr);
    if (t->depth) glDeleteTextures(1, &t->depth);
    if (t->cov[0]) glDeleteTextures(2, t->cov);
    if (t->upFbo) glDeleteFramebuffers(1, &t->upFbo);
    if (t->up[0]) glDeleteTextures(2, t->up);
    if (t->upCov) glDeleteTextures(1, &t->upCov);
    memset(t, 0, sizeof *t);
}

static GLenum TexTarget(const Target *t) {
    return t->samples > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
}

static void TargetAttach(Target *t) {
    static const GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    GLenum tt = TexTarget(t);
    glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tt, t->color[t->cur], 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, tt, t->attr, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, tt, t->depth, 0);
    glDrawBuffers(2, bufs);
}

/* A multisampled texture of n samples */
static GLuint NewTexMs(GLenum ifmt, int w, int h, int n) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, t);
    glTexImage2DMultisample(GL_TEXTURE_2D_MULTISAMPLE, n, ifmt, w, h, GL_TRUE);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, 0);
    return t;
}

/* Sizes target t for a frame of w x h at scale s with n samples (1: a frame target). */
static BOOL TargetSize(Target *t, int w, int h, int s, int n) {
    GLenum tt = n > 1 ? GL_TEXTURE_2D_MULTISAMPLE : GL_TEXTURE_2D;
    if (t->fbo && t->W == w * s && t->H == h * s && t->samples == n) {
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
    if (n > 1) {
        t->color[0] = NewTexMs(GL_RGBA8, t->W, t->H, n);
        t->color[1] = NewTexMs(GL_RGBA8, t->W, t->H, n);
        t->attr = NewTexMs(GL_RGBA8, t->W, t->H, n);
        t->depth = NewTexMs(GL_DEPTH32F_STENCIL8, t->W, t->H, n);
    } else {
        t->color[0] = NewTex(GL_RGBA8, t->W, t->H, GL_RGBA, GL_UNSIGNED_BYTE);
        t->color[1] = NewTex(GL_RGBA8, t->W, t->H, GL_RGBA, GL_UNSIGNED_BYTE);
        t->attr = NewTex(GL_RGBA8, t->W, t->H, GL_RGBA, GL_UNSIGNED_BYTE);
        t->depth = NewTex(GL_DEPTH32F_STENCIL8, t->W, t->H, GL_DEPTH_STENCIL, GL_FLOAT_32_UNSIGNED_INT_24_8_REV);
        t->cov[0] = NewTex(GL_R8, t->W, t->H, GL_RED, GL_UNSIGNED_BYTE);
        t->cov[1] = NewTex(GL_R8, t->W, t->H, GL_RED, GL_UNSIGNED_BYTE);
    }
    glGenFramebuffers(1, &t->fbo);
    glGenFramebuffers(1, &t->postFbo);
    glGenFramebuffers(1, &t->dsFbo);
    glBindFramebuffer(GL_FRAMEBUFFER, t->dsFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_DEPTH_STENCIL_ATTACHMENT, tt, t->depth, 0);
    {
        static const GLenum none = GL_NONE;
        glDrawBuffers(1, &none);
    }
    TargetAttach(t);
    if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
        Port_Log("OpenGL: 3D frame target incomplete\n");
        TargetFree(t);
        return FALSE;
    }
    return TRUE;
}

/* ==================================================================== */
/* Drawing a list                                                       */
/* ==================================================================== */

static void SetPolyUniforms(const HwAccel3d *f, const GpuBatch *b, BOOL wbuf) {
    int fmt = (int)((b->tex >> 26) & 7);
    int mode = (int)((b->attr >> 4) & 3);
    BOOL textured = (f->disp3dcnt & D3_TEXTURE) && fmt != 0;
    int alpha = (int)((b->attr >> 16) & 31);
    if (alpha == 0) alpha = 31; /* wireframe */
    glUniform1i(G.up.texFmt, textured ? fmt : 0);
    glUniform1i(G.up.mode, mode);
    glUniform1f(G.up.polyAlpha, (float)alpha);
    glUniform1i(G.up.wbuf, wbuf);
    glUniform1f(G.up.depthBias, (b->attr & PA_DEPTH_EQUAL) ? (wbuf ? 255.0f : 512.0f) : 0.0f);
    if (textured) {
        GpuTex *e = GpuTex_Get(b->tex, b->pltt);
        int repS = (b->tex >> 16) & 1, repT = (b->tex >> 17) & 1, flipS = (b->tex >> 18) & 1, flipT = (b->tex >> 19) & 1;
        BOOL lin = G.filter == PORT_TEXFILTER_ALL || (G.filter == PORT_TEXFILTER_WORLD && (repS || repT));
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(GL_TEXTURE_2D, e ? (GLuint)e->tex : 0);
        glUniform2i(G.up.texSize, 8 << ((b->tex >> 20) & 7), 8 << ((b->tex >> 23) & 7));
        glUniform4i(G.up.wrap, repS, repT, flipS, flipT);
        glUniform1i(G.up.filter, lin);
        if (lin) {
            int ws = !repS ? 2 : flipS ? 1 : 0, wt = !repT ? 2 : flipT ? 1 : 0;
            glBindSampler(0, G.samplers[ws * 3 + wt]);
        } else {
            glBindSampler(0, 0);
        }
    } else {
        glUniform1i(G.up.filter, 0);
        glBindSampler(0, 0);
    }
}

/* Every attribute and the depth are written, as for an opaque pixel. */
static void OpaqueState(const GpuBatch *b) {
    u32 id = (b->attr >> 24) & 63;
    glUniform4f(G.up.attr, (float)id / 63.0f, (b->attr & PA_FOG) ? 1.0f : 0.0f, 1.0f, 0.0f);
    glColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDisablei(GL_BLEND, 0);
    glDepthMask(GL_TRUE);
    glStencilFunc(GL_ALWAYS, 0x80, 0xFF);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
}

static void DrawBatch(const HwAccel3d *f, const GpuBatch *b, BOOL wbuf) {
    u32 id = (b->attr >> 24) & 63;
    BOOL fog = (b->attr & PA_FOG) != 0;
    int alpha = (int)((b->attr >> 16) & 31);
    GLenum prim = GL_TRIANGLES;
    SetPolyUniforms(f, b, wbuf);
    glDepthFunc((b->attr & PA_DEPTH_EQUAL) ? GL_LEQUAL : GL_LESS);
    glPolygonMode(GL_FRONT_AND_BACK, b->wire ? GL_LINE : GL_FILL);
    if (!b->trans) {
        OpaqueState(b);
        glUniform1i(G.up.pass, 2);
        glDrawArrays(prim, b->first, b->count);
        return;
    }
    if (alpha == 31 || alpha == 0) {
        /* the fragments of alpha 31 (from a texture with alpha) are drawn as opaque */
        OpaqueState(b);
        glUniform1i(G.up.pass, 0);
        glDrawArrays(prim, b->first, b->count);
    }
    glUniform1i(G.up.pass, 1);
    /* attr: keep the opaque ID, clear the edge flag, and the fog flag unless this polygon has it
     * too */
    glUniform4f(G.up.attr, 0.0f, 0.0f, 0.0f, 0.0f);
    glColorMaski(1, GL_FALSE, fog ? GL_FALSE : GL_TRUE, GL_TRUE, GL_FALSE);
    glDepthMask((b->attr & PA_TRANS_DEPTH) ? GL_TRUE : GL_FALSE);
    glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
    if (f->disp3dcnt & D3_BLEND) {
        /* replace the colour of pixels without alpha */
        glDisablei(GL_BLEND, 0);
        glStencilFunc(GL_NOTEQUAL, (GLint)(0xC0 | id), 0x80);
        glDrawArrays(prim, b->first, b->count);
        /* blend over the others, except those of this ID; the larger alpha stays */
        glEnablei(GL_BLEND, 0);
        glStencilFunc(GL_NOTEQUAL, (GLint)(0xC0 | id), 0xFF);
        glDrawArrays(prim, b->first, b->count);
        glDisablei(GL_BLEND, 0);
    } else {
        glDisablei(GL_BLEND, 0);
        glStencilFunc(GL_NOTEQUAL, (GLint)(0xC0 | id), 0xFF);
        glDrawArrays(prim, b->first, b->count);
    }
}

static void DrawList(const HwAccel3d *f, const HwAccelList *l, Target *t) {
    int i, nv = 0, nb = 0;
    BOOL wbuf = (l->swapParam & 2) != 0;
    GpuBatch_Build(f, l, t->S, &nv, &nb);
    if (!nv) return;

    glBindVertexArray(G.vao);
    glBindBuffer(GL_ARRAY_BUFFER, G.vbo);
    if ((size_t)nv * sizeof(GpuVtx) > G.vboSize) {
        G.vboSize = (size_t)nv * sizeof(GpuVtx) * 2;
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)G.vboSize, NULL, GL_STREAM_DRAW);
    } else {
        glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)G.vboSize, NULL, GL_STREAM_DRAW); /* orphan */
    }
    glBufferSubData(GL_ARRAY_BUFFER, 0, (GLsizeiptr)((size_t)nv * sizeof(GpuVtx)), gGpuVtx);

    glUseProgram(G.polyProg);
    glUniform2f(G.up.size, (float)t->W, (float)t->H);
    glUniform1f(G.up.alphaRef, (f->disp3dcnt & D3_ALPHA_TEST) ? (float)(Rr8(f->rregs, RR_ALPHA_REF) & 31) : -1.0f);
    glUniform1i(G.up.highlight, (f->disp3dcnt & D3_HIGHLIGHT) != 0);
    {
        float toon[32 * 3];
        for (i = 0; i < 32; i++) {
            u32 c = Rr16(f->rregs, RR_TOON_TABLE + (u32)i * 2);
            toon[i * 3] = (float)Exp6((int)(c & 31));
            toon[i * 3 + 1] = (float)Exp6((int)((c >> 5) & 31));
            toon[i * 3 + 2] = (float)Exp6((int)((c >> 10) & 31));
        }
        glUniform3fv(G.up.toon, 32, toon);
    }
    glUniform1i(G.up.tex, 0);
    glEnable(GL_DEPTH_TEST);
    glEnable(GL_STENCIL_TEST);
    glStencilMask(0xFF);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE);
    glBlendEquationSeparate(GL_FUNC_ADD, GL_MAX);
    for (i = 0; i < nb; i++) DrawBatch(f, &gGpuBatch[i], wbuf);
    glPolygonMode(GL_FRONT_AND_BACK, GL_FILL);
    glColorMaski(1, GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glDisablei(GL_BLEND, 0);
    glDisable(GL_STENCIL_TEST);
    glDisable(GL_DEPTH_TEST);
    glBindSampler(0, 0);
}

/* Draws a full-screen quad with the bound program. On a multisampled target it is drawn once per
 * sample, with that sample in the uniform at sampleLoc and alone in the sample mask: OpenGL 3.3 has
 * no per-sample shading (gl_SampleID). */
static void DrawPerSample(const Target *t, GLint sampleLoc) {
    int i;
    if (t->samples <= 1) {
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        return;
    }
    glEnable(GL_SAMPLE_MASK);
    for (i = 0; i < t->samples; i++) {
        glSampleMaski(0, 1u << i);
        glUniform1i(sampleLoc, i);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    }
    glSampleMaski(0, ~0u);
    glDisable(GL_SAMPLE_MASK);
}

/* Clears the target for a list (gpu3d.c, clear_rows). */
static void ClearList(const HwAccel3d *f, Target *t, BOOL keepColor) {
    u32 cc = Rr32(f->rregs, RR_CLEAR_COLOR);
    float cid = (float)((cc >> 24) & 63) / 63.0f, cfog = (cc & 0x8000) ? 1.0f : 0.0f;
    float cd = (float)ExpandDepth(Rr16(f->rregs, RR_CLEAR_DEPTH)) / 16777216.0f;
    float attr[4], col[4];
    int ca = (int)((cc >> 16) & 31);
    attr[0] = cid;
    attr[1] = cfog;
    attr[2] = 0.0f;
    attr[3] = 0.0f;
    glViewport(0, 0, t->W, t->H);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glStencilMask(0xFF);
    glClearBufferfv(GL_COLOR, 1, attr);
    glClearDepth(cd);
    glClearStencil(0);
    glClear(GL_DEPTH_BUFFER_BIT | GL_STENCIL_BUFFER_BIT);
    if (keepColor) {
        /* set stencil bit 7 where the kept colours have alpha */
        glBindFramebuffer(GL_FRAMEBUFFER, t->dsFbo);
        glUseProgram(t->samples > 1 ? G.stencilMsProg : G.stencilProg);
        glUniform1i(t->samples > 1 ? G.stmColor : G.stColor, 0);
        glActiveTexture(GL_TEXTURE0);
        glBindTexture(TexTarget(t), t->color[t->cur]);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(GL_ALWAYS, 0x80, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        glBindVertexArray(G.emptyVao);
        DrawPerSample(t, G.stmSample);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        glBindFramebuffer(GL_FRAMEBUFFER, t->fbo);
        return;
    }
    if (f->disp3dcnt & D3_CLEAR_IMAGE) {
        static u16 img[256 * 256 * 2];
        static u8 raw[0x20000 * 2];
        u32 ofs = Rr16(f->rregs, RR_CLRIMAGE_OFS);
        int i;
        GpuTex_Read(0, 0x40000, 0x20000, raw);
        GpuTex_Read(0, 0x60000, 0x20000, raw + 0x20000);
        for (i = 0; i < 256 * 256; i++) {
            img[i * 2] = (u16)(raw[i * 2] | (raw[i * 2 + 1] << 8));
            img[i * 2 + 1] = (u16)(raw[0x20000 + i * 2] | (raw[0x20000 + i * 2 + 1] << 8));
        }
        if (!G.clearImg) G.clearImg = NewTex(GL_RG16UI, 256, 256, GL_RG_INTEGER, GL_UNSIGNED_SHORT);
        glBindTexture(GL_TEXTURE_2D, G.clearImg);
        glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, 256, 256, GL_RG_INTEGER, GL_UNSIGNED_SHORT, img);
        glUseProgram(G.clearProg);
        glUniform1i(G.ci.img, 0);
        glUniform2i(G.ci.ofs, (int)(ofs & 0xFF), (int)((ofs >> 8) & 0xFF));
        glUniform1i(G.ci.s, t->S);
        glUniform1i(G.ci.h, t->H);
        glUniform2i(G.ci.origin, f->tv ? HW_TV_ORIGIN_X + HW_TV_SIDE(f->tv) : 0, f->tv ? HW_TV_ORIGIN_Y : 0);
        glBindVertexArray(G.emptyVao);
        glEnable(GL_DEPTH_TEST);
        glDepthFunc(GL_ALWAYS);
        glUniform1i(G.ci.stencilPass, 0);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisable(GL_DEPTH_TEST);
        glColorMask(GL_FALSE, GL_FALSE, GL_FALSE, GL_FALSE);
        glEnable(GL_STENCIL_TEST);
        glStencilFunc(GL_ALWAYS, 0x80, 0xFF);
        glStencilOp(GL_KEEP, GL_KEEP, GL_REPLACE);
        glUniform1i(G.ci.stencilPass, 1);
        glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
        glDisable(GL_STENCIL_TEST);
        glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
        return;
    }
    col[0] = (float)Exp6((int)(cc & 31)) / 63.0f;
    col[1] = (float)Exp6((int)((cc >> 5) & 31)) / 63.0f;
    col[2] = (float)Exp6((int)((cc >> 10) & 31)) / 63.0f;
    col[3] = ca ? (float)(ca + 1) / 32.0f : 0.0f;
    glClearBufferfv(GL_COLOR, 0, col);
    if (ca) {
        glClearStencil(0x80);
        glClear(GL_STENCIL_BUFFER_BIT);
        glClearStencil(0);
    }
}

/* Edge marking and fog (gpu3d.c, finish_band) */
static void PostList(const HwAccel3d *f, Target *t) {
    const u32 *rr = f->rregs;
    const PostUniforms *u = t->samples > 1 ? &G.ppm : &G.pp;
    GLenum tt = TexTarget(t);
    int i;
    if (!(f->disp3dcnt & (D3_EDGE | D3_FOG))) return;
    glBindFramebuffer(GL_FRAMEBUFFER, t->postFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, tt, t->color[t->cur ^ 1], 0);
    {
        static const GLenum buf0 = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &buf0);
    }
    glViewport(0, 0, t->W, t->H);
    glUseProgram(t->samples > 1 ? G.postMsProg : G.postProg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(tt, t->color[t->cur]);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(tt, t->attr);
    glActiveTexture(GL_TEXTURE2);
    glBindTexture(tt, t->depth);
    glActiveTexture(GL_TEXTURE0);
    glUniform1i(u->color, 0);
    glUniform1i(u->attr, 1);
    glUniform1i(u->depth, 2);
    glUniform2i(u->size, t->W, t->H);
    glUniform1i(u->edge, (f->disp3dcnt & D3_EDGE) != 0);
    glUniform1i(u->fog, (f->disp3dcnt & D3_FOG) != 0);
    glUniform1i(u->s, t->S);
    {
        float ec[8 * 3];
        int table[34];
        u32 cc = Rr32(rr, RR_CLEAR_COLOR), fc = Rr32(rr, RR_FOG_COLOR);
        for (i = 0; i < 8; i++) {
            u32 c = Rr16(rr, RR_EDGE_COLOR + (u32)i * 2);
            ec[i * 3] = (float)Exp6((int)(c & 31));
            ec[i * 3 + 1] = (float)Exp6((int)((c >> 5) & 31));
            ec[i * 3 + 2] = (float)Exp6((int)((c >> 10) & 31));
        }
        glUniform3fv(u->edgeColor, 8, ec);
        glUniform1i(u->clearId, (int)((cc >> 24) & 63));
        glUniform1f(u->clearZ, (float)ExpandDepth(Rr16(rr, RR_CLEAR_DEPTH)));
        glUniform4f(u->fogColor, (float)Exp6((int)(fc & 31)), (float)Exp6((int)((fc >> 5) & 31)),
                    (float)Exp6((int)((fc >> 10) & 31)), (float)((fc >> 16) & 31));
        glUniform1i(u->fogOfs, (int)((Rr16(rr, RR_FOG_OFFSET) & 0x7FFF) * 0x200));
        glUniform1i(u->fogShift, (int)((f->disp3dcnt >> 8) & 15));
        glUniform1i(u->fogAlphaOnly, (f->disp3dcnt & D3_FOG_ALPHA) != 0);
        for (i = 0; i < 32; i++) table[i + 1] = (int)(Rr8(rr, RR_FOG_TABLE + (u32)i) & 0x7F);
        table[0] = table[1];
        table[33] = table[32];
        glUniform1iv(u->fogTable, 34, table);
    }
    glBindVertexArray(G.emptyVao);
    DrawPerSample(t, u->sample);
    t->cur ^= 1;
    TargetAttach(t);
}

static void Render3dDo(const HwAccel3d *f, Target *t);

static void Render3d(void *user, const HwAccel3d *f) {
    u64 t0;
    (void)user;
    if (gGpuStat.on < 0) gGpuStat.on = getenv("RH_GLSTAT") != NULL;
    t0 = Platform_TicksNs();
    Render3dDo(f, &G.tgt[f->serial & 1]);
    gGpuStat.renderNs += Platform_TicksNs() - t0;
    if (gGpuStat.on && ++gGpuStat.frames == 600) {
        Port_Log("gl 3d frame ms: render %.2f read %.2f compose %.2f; reads %u, textures hashed %u (%.0f KB), uploaded %u, cached %d; "
                 "in between: %u frames, %.2f ms each\n",
                 gGpuStat.renderNs / 600e6, gGpuStat.readNs / 600e6, gGpuStat.composeNs / 600e6, gGpuStat.reads, gGpuStat.hashes,
                 gGpuStat.hashBytes / 1024.0, gGpuStat.uploads, GpuTex_Count(), gGpuStat.ipFrames,
                 gGpuStat.ipFrames ? gGpuStat.ipNs / 1e6 / gGpuStat.ipFrames : 0.0);
        memset(&gGpuStat, 0, sizeof gGpuStat);
        gGpuStat.on = 1;
    }
}

/* Draws a frame in between (hw_interp) into G.ip, which is shown in place of the frame targets
 * until f is NULL. */
static void Render3dIp(void *user, const HwAccel3d *f) {
    u64 t0 = Platform_TicksNs();
    (void)user;
    if (!f) {
        G.ipOn = FALSE;
        return;
    }
    Render3dDo(f, &G.ip);
    G.ipOn = G.ip.valid;
    gGpuStat.ipNs += Platform_TicksNs() - t0;
    gGpuStat.ipFrames++;
}

/* MSAA's sample count for a target of w x h: what was asked, limited by the context and by a size
 * of about 160 MB (20 bytes a sample) for the multisampled target. 1 is off. */
static int MsSamples(int w, int h) {
    int n = G.msaa;
    if (n > G.maxSamples) n = G.maxSamples;
    while (n > 1 && (double)w * h * n > 8e6) n /= 2;
    return n > 1 ? n : 1;
}

/* Binds the target's post framebuffer with two textures as attachments 0 and 1. */
static void PostTargets(Target *t, GLuint color, GLuint cov) {
    static const GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    glBindFramebuffer(GL_FRAMEBUFFER, t->postFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, color, 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, cov, 0);
    glDrawBuffers(2, bufs);
    glViewport(0, 0, t->W, t->H);
    glBindVertexArray(G.emptyVao);
}

/* MSAA: resolves ms into frame target t, with its coverage. */
static void Resolve(Target *t, const Target *ms) {
    PostTargets(t, t->color[t->cur], t->cov[t->cur]);
    glUseProgram(G.resolveProg);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D_MULTISAMPLE, ms->color[ms->cur]);
    glUniform1i(G.rs.color, 0);
    glUniform1i(G.rs.n, ms->samples);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
    t->covValid = TRUE;
}

/* FXAA over frame target t's picture, into its other colour and coverage textures */
static void Fxaa(Target *t) {
    PostTargets(t, t->color[t->cur ^ 1], t->cov[t->cur ^ 1]);
    glUseProgram(G.fxaaProg);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, t->cov[t->cur]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->color[t->cur]);
    glUniform1i(G.fx.color, 0);
    glUniform1i(G.fx.cov, 1);
    glUniform1i(G.fx.haveCov, t->covValid);
    glUniform2i(G.fx.size, t->W, t->H);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
    t->cur ^= 1;
    t->covValid = TRUE;
    TargetAttach(t);
}

/* The scale to draw at for a picture shown at scale n: n over 1.5 (quality) or 2 (performance),
 * rounded to a whole scale. It is n with FSR off, at scale 1 or if the shaders did not compile. */
static int FsrScale(int n) {
    int s;
    if (G.fsr <= 0 || !G.easuProg || !G.rcasProg || n < 2) return n;
    s = G.fsr == 1 ? (n * 2 + 1) / 3 : (n + 1) / 2;
    return s < 1 ? 1 : s >= n ? n : s;
}

/* FSR 1 over frame target t's picture: EASU scales it up to scale n and RCAS sharpens it, into the
 * target's up textures. The constants are those of FsrEasuCon and FsrRcasCon (ffx_fsr1.h). */
static void Fsr(Target *t, int n) {
    static const GLenum bufs[2] = { GL_COLOR_ATTACHMENT0, GL_COLOR_ATTACHMENT1 };
    int w = t->baseW * n, h = t->baseH * n;
    float iw = (float)t->W, ih = (float)t->H, ow = (float)w, oh = (float)h;
    if (!t->upFbo || t->upW != w || t->upH != h) {
        if (t->up[0]) glDeleteTextures(2, t->up);
        if (t->upCov) glDeleteTextures(1, &t->upCov);
        if (!t->upFbo) glGenFramebuffers(1, &t->upFbo);
        t->up[0] = NewTex(GL_RGBA8, w, h, GL_RGBA, GL_UNSIGNED_BYTE);
        t->up[1] = NewTex(GL_RGBA8, w, h, GL_RGBA, GL_UNSIGNED_BYTE);
        t->upCov = NewTex(GL_R8, w, h, GL_RED, GL_UNSIGNED_BYTE);
        t->upW = w;
        t->upH = h;
    }
    t->upS = n;
    glBindFramebuffer(GL_FRAMEBUFFER, t->upFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->up[0], 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, t->upCov, 0);
    glDrawBuffers(2, bufs);
    glViewport(0, 0, w, h);
    glBindVertexArray(G.emptyVao);
    glUseProgram(G.easuProg);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, t->cov[t->cur]);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->color[t->cur]);
    glUniform1i(G.ea.color, 0);
    glUniform1i(G.ea.cov, 1);
    glUniform1i(G.ea.haveCov, t->covValid);
    glUniform2i(G.ea.size, t->W, t->H);
    glUniform4f(G.ea.con[0], iw / ow, ih / oh, 0.5f * iw / ow - 0.5f, 0.5f * ih / oh - 0.5f);
    glUniform4f(G.ea.con[1], 1.0f / iw, 1.0f / ih, 1.0f / iw, -1.0f / ih);
    glUniform4f(G.ea.con[2], -1.0f / iw, 2.0f / ih, 1.0f / iw, 2.0f / ih);
    glUniform4f(G.ea.con[3], 0.0f, 4.0f / ih, 0.0f, 0.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    /* RCAS reads upCov, so it is no longer attached */
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, t->up[1], 0);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT1, GL_TEXTURE_2D, 0, 0);
    glDrawBuffers(1, bufs);
    glUseProgram(G.rcasProg);
    glActiveTexture(GL_TEXTURE1);
    glBindTexture(GL_TEXTURE_2D, t->upCov);
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, t->up[0]);
    glUniform1i(G.rc.color, 0);
    glUniform1i(G.rc.cov, 1);
    glUniform2i(G.rc.size, w, h);
    /* 0.2 stops below the sharpest, as in AMD's sample */
    glUniform4f(G.rc.con, (float)pow(2.0, -0.2), 0.0f, 0.0f, 0.0f);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    t->upValid = TRUE;
}

static void Render3dDo(const HwAccel3d *f, Target *t) {
    Target *d = t;
    int i, n, rs = FsrScale(G.scale);
    GpuTex_Frame();
    if (!TargetSize(t, f->w, f->h, rs, 1)) return;
    t->upValid = FALSE;
    t->serial = f->serial;
    t->tv = f->tv;
    t->valid = TRUE;
    t->covValid = FALSE;
    /* MSAA: draw into the multisampled target and resolve into the frame's */
    n = MsSamples(t->W, t->H);
    if (n > 1 && TargetSize(&G.ms, f->w, f->h, rs, n)) d = &G.ms;
    else if (G.ms.fbo) TargetFree(&G.ms);
    TargetAttach(d);
    glDisable(GL_SCISSOR_TEST);
    glDisable(GL_BLEND);
    for (i = 0; i < f->nlist; i++) {
        const HwAccelList *l = &f->list[i];
        glBindFramebuffer(GL_FRAMEBUFFER, d->fbo);
        ClearList(f, d, l->keepColor);
        DrawList(f, l, d);
        PostList(f, d);
    }
    if (f->nlist == 0) {
        glBindFramebuffer(GL_FRAMEBUFFER, d->fbo);
        ClearList(f, d, FALSE);
    }
    if (d != t) Resolve(t, d);
    if (G.fxaa) Fxaa(t);
    if (rs < G.scale) Fsr(t, G.scale);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
}

/* ==================================================================== */
/* Read back, hand over                                                 */
/* ==================================================================== */

static void Read3dDo(u32 serial, u16 *color, u8 *alpha, int w, int h);

static void Read3d(void *user, u32 serial, u16 *color, u8 *alpha, int w, int h) {
    u64 t0 = Platform_TicksNs();
    (void)user;
    Read3dDo(serial, color, alpha, w, h);
    gGpuStat.readNs += Platform_TicksNs() - t0;
    gGpuStat.reads++;
}

/* Reads the 3D picture back for the DS's display capture. A blocking read would serialise the
 * frame: the processor waits for the graphics chip, so neither runs ahead, and that costs far
 * more than the copy itself (at 144 Hz the title screen loses a third of its pictures). The
 * copy goes to a pixel buffer instead and is collected on the next frame, so the capture sees
 * the 3D of the frame before it. */
static void Read3dDo(u32 serial, u16 *color, u8 *alpha, int w, int h) {
    Target *t = &G.tgt[serial & 1];
    GLsizeiptr bytes = (GLsizeiptr)w * (GLsizeiptr)h * 4;
    int cur = G.readCur, prev = (cur + RH_READ_BUFS - 1) % RH_READ_BUFS; /* written a frame ago */
    const u8 *px;
    int x, y;
    if (!t->valid || t->serial != serial || w * h > 640 * 480) {
        memset(color, 0, (size_t)(w * h) * sizeof(u16));
        memset(alpha, 0, (size_t)(w * h));
        return;
    }
    if (!G.readFbo || G.readW != w || G.readH != h) {
        if (G.readTex) glDeleteTextures(1, &G.readTex);
        if (!G.readFbo) glGenFramebuffers(1, &G.readFbo);
        G.readTex = NewTex(GL_RGBA8, w, h, GL_RGBA, GL_UNSIGNED_BYTE);
        glBindFramebuffer(GL_FRAMEBUFFER, G.readFbo);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, G.readTex, 0);
        G.readW = w;
        G.readH = h;
        /* a new size: the buffers hold a picture of the old one */
        if (G.readPbo[0]) glDeleteBuffers(RH_READ_BUFS, G.readPbo);
        memset(G.readPbo, 0, sizeof G.readPbo);
        memset(G.readPboFull, 0, sizeof G.readPboFull);
    }
    if (!G.readPbo[0]) {
        int i;
        glGenBuffers(RH_READ_BUFS, G.readPbo);
        for (i = 0; i < RH_READ_BUFS; i++) {
            glBindBuffer(GL_PIXEL_PACK_BUFFER, G.readPbo[i]);
            glBufferData(GL_PIXEL_PACK_BUFFER, bytes, NULL, GL_STREAM_READ);
        }
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
    }
    glBindFramebuffer(GL_READ_FRAMEBUFFER, t->fbo);
    glReadBuffer(GL_COLOR_ATTACHMENT0);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, G.readFbo);
    {
        static const GLenum buf0 = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &buf0);
    }
    glBlitFramebuffer(0, 0, t->W, t->H, 0, 0, w, h, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_READ_FRAMEBUFFER, G.readFbo);
    glPixelStorei(GL_PACK_ALIGNMENT, 4);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, G.readPbo[cur]);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, NULL); /* into the buffer; not waited for */
    G.readPboFull[cur] = TRUE;
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    G.readCur = (cur + 1) % RH_READ_BUFS;
    if (!G.readPboFull[prev]) { /* the first frame after a start or a change of size */
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        memset(color, 0, (size_t)(w * h) * sizeof(u16));
        memset(alpha, 0, (size_t)(w * h));
        return;
    }
    glBindBuffer(GL_PIXEL_PACK_BUFFER, G.readPbo[prev]);
    px = (const u8 *)glMapBufferRange(GL_PIXEL_PACK_BUFFER, 0, bytes, GL_MAP_READ_BIT);
    if (px == NULL) {
        glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
        memset(color, 0, (size_t)(w * h) * sizeof(u16));
        memset(alpha, 0, (size_t)(w * h));
        return;
    }
    for (y = 0; y < h; y++) {
        const u8 *s = px + (size_t)(h - 1 - y) * (size_t)w * 4;
        for (x = 0; x < w; x++, s += 4) {
            int r = (s[0] * 63 + 127) / 255, g = (s[1] * 63 + 127) / 255, b = (s[2] * 63 + 127) / 255;
            int a = s[3] ? (s[3] * 32 + 127) / 255 - 1 : 0;
            color[y * w + x] = (u16)((r >> 1) | ((g >> 1) << 5) | ((b >> 1) << 10));
            alpha[y * w + x] = (u8)(a < 0 ? 0 : a > 31 ? 31 : a);
        }
    }
    glUnmapBuffer(GL_PIXEL_PACK_BUFFER);
    glBindBuffer(GL_PIXEL_PACK_BUFFER, 0);
}

static void Load3d(void *user, u32 serial, u32 tv, const u16 *color, const u8 *alpha, int w, int h) {
    Target *t = &G.tgt[serial & 1];
    int baseW = tv ? HW_TV_FRAME_W(tv) : SCR_W, baseH = tv ? HW_TV_H : SCR_H, s = w / baseW, y, x;
    static u32 px[HW_TV_WMAX * HW_TV_H * 4];
    (void)user;
    if (s < 1 || w != baseW * s || h != baseH * s || w * h > HW_TV_WMAX * HW_TV_H * 4) {
        /* a picture of another size, from a loaded state: show none */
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
    glBindTexture(GL_TEXTURE_2D, t->color[t->cur]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, px);
}

/* ==================================================================== */
/* Composition                                                          */
/* ==================================================================== */

static GLuint ComposeScreen(int i, const u16 *rec, int w, int h, BOOL dsScreen) {
    u32 serial = gpu2d_records_3d();
    const Target *t = &G.tgt[serial & 1];
    BOOL have = t->valid && t->serial == serial;
    /* hw_interp: show the frame in between, if it is for the same kind of screen */
    if (G.ipOn && G.ip.valid && t->valid && (G.ip.tv & ~(u32)HW_TV_LAYER1) == (t->tv & ~(u32)HW_TV_LAYER1)) {
        t = &G.ip;
        have = TRUE;
    }
    int n = G.scale;
    /* no tv frame this time: the last one stays up, as with the software presenter */
    if (!rec) return G.outTex[i];
    if (!G.recTex[i] || G.recW[i] != w || G.recH[i] != h) {
        if (G.recTex[i]) glDeleteTextures(1, &G.recTex[i]);
        G.recTex[i] = NewTex(GL_RGBA16UI, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT);
        G.recW[i] = w;
        G.recH[i] = h;
    }
    /* NewTex binds unit 0, so this comes before the records are bound there. */
    if (!G.outTex[i] || G.outW[i] != w * n || G.outH[i] != h * n) {
        if (G.outTex[i]) glDeleteTextures(1, &G.outTex[i]);
        G.outTex[i] = NewTex(GL_RGBA8, w * n, h * n, GL_RGBA, GL_UNSIGNED_BYTE);
        G.outW[i] = w * n;
        G.outH[i] = h * n;
    }
    glActiveTexture(GL_TEXTURE0);
    glBindTexture(GL_TEXTURE_2D, G.recTex[i]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 2);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA_INTEGER, GL_UNSIGNED_SHORT, rec);
    glBindFramebuffer(GL_FRAMEBUFFER, G.outFbo);
    glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, G.outTex[i], 0);
    {
        static const GLenum buf0 = GL_COLOR_ATTACHMENT0;
        glDrawBuffers(1, &buf0);
    }
    glViewport(0, 0, w * n, h * n);
    glUseProgram(G.composeProg);
    glUniform1i(G.cp.rec, 0);
    glUniform1i(G.cp.tex3d, 1);
    glUniform1i(G.cp.n, n);
    glUniform2i(G.cp.recSize, w, h);
    glUniform1i(G.cp.have3d, have);
    glUniform1i(G.cp.validW, w);
    if (have) {
        /* Record pixel p shows 3D pixel p + off. The offset differs from 0 for a tv frame on a DS
         * screen, a DS frame on the tv screen, and tv frames of different widths, which are
         * centered. */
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
        glUniform2i(G.cp.off, ox, oy);
        glUniform2i(G.cp.base3d, t->baseW, t->baseH);
        /* with FSR 1, the scaled-up picture and its coverage */
        glUniform1i(G.cp.s3d, t->upValid ? t->upS : t->S);
        glActiveTexture(GL_TEXTURE1);
        glBindTexture(GL_TEXTURE_2D, t->upValid ? t->up[1] : t->color[t->cur]);
        glActiveTexture(GL_TEXTURE2);
        glBindTexture(GL_TEXTURE_2D, t->upValid ? t->upCov : t->cov[t->cur]);
        glActiveTexture(GL_TEXTURE0);
    }
    glUniform1i(G.cp.cov, 2);
    glUniform1i(G.cp.haveCov, have && (t->covValid || t->upValid));
    glBindVertexArray(G.emptyVao);
    glDrawArrays(GL_TRIANGLE_STRIP, 0, 4);
    return G.outTex[i];
}

static void Compose(void *user, PlatformGlScreens *out) {
    u64 t0 = Platform_TicksNs();
    (void)user;
    glDisable(GL_BLEND);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_STENCIL_TEST);
    out->tex[PORT_SCREEN_TOP] = ComposeScreen(0, gpu2d_records(0), SCR_W, SCR_H, TRUE);
    out->tex[PORT_SCREEN_BOTTOM] = ComposeScreen(1, gpu2d_records(1), SCR_W, SCR_H, TRUE);
    out->tex[PORT_SCREEN_TV] = ComposeScreen(2, gpu2d_tv_records(), gpu2d_tv_width(), HW_TV_H, FALSE);
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    gGpuStat.composeNs += Platform_TicksNs() - t0;
}

/* ==================================================================== */
/* Lifetime                                                             */
/* ==================================================================== */

static const HwAccel kAccel = { Render3d, Read3d, Load3d, NULL, Render3dIp };

static void FreeGl(void) {
    int i;
    GpuTex_Clear();
    for (i = 0; i < 2; i++) TargetFree(&G.tgt[i]);
    TargetFree(&G.ip);
    G.ipOn = FALSE;
    if (G.polyProg) glDeleteProgram(G.polyProg);
    if (G.clearProg) glDeleteProgram(G.clearProg);
    if (G.stencilProg) glDeleteProgram(G.stencilProg);
    if (G.postProg) glDeleteProgram(G.postProg);
    if (G.composeProg) glDeleteProgram(G.composeProg);
    if (G.stencilMsProg) glDeleteProgram(G.stencilMsProg);
    if (G.postMsProg) glDeleteProgram(G.postMsProg);
    if (G.resolveProg) glDeleteProgram(G.resolveProg);
    if (G.fxaaProg) glDeleteProgram(G.fxaaProg);
    if (G.easuProg) glDeleteProgram(G.easuProg);
    if (G.rcasProg) glDeleteProgram(G.rcasProg);
    TargetFree(&G.ms);
    if (G.vao) glDeleteVertexArrays(1, &G.vao);
    if (G.emptyVao) glDeleteVertexArrays(1, &G.emptyVao);
    if (G.vbo) glDeleteBuffers(1, &G.vbo);
    if (G.samplers[0]) glDeleteSamplers(9, G.samplers);
    if (G.clearImg) glDeleteTextures(1, &G.clearImg);
    if (G.readFbo) glDeleteFramebuffers(1, &G.readFbo);
    if (G.readTex) glDeleteTextures(1, &G.readTex);
    if (G.readPbo[0]) glDeleteBuffers(RH_READ_BUFS, G.readPbo);
    if (G.outFbo) glDeleteFramebuffers(1, &G.outFbo);
    for (i = 0; i < 3; i++) {
        if (G.recTex[i]) glDeleteTextures(1, &G.recTex[i]);
        if (G.outTex[i]) glDeleteTextures(1, &G.outTex[i]);
    }
    memset(&G, 0, sizeof G);
}

/* The multisampled variant of a full-screen pass: its fragment shader with MS defined */
static GLuint ProgramMs(const char *name, const char *fs) {
    static const char kDef[] = "#define MS 1\n";
    size_t n = strlen(fs);
    char *src = (char *)malloc(sizeof kDef + n);
    GLuint p;
    if (!src) return 0;
    memcpy(src, kDef, sizeof kDef - 1);
    memcpy(src + sizeof kDef - 1, fs, n + 1);
    p = GlApi_Program(name, kQuadVs, src, NULL);
    free(src);
    return p;
}

/* An FSR 1 pass's program, from the pieces listed at kFsrHead */
static GLuint ProgramFsr(const char *name, const char *pre, const char *mainFs) {
    const char *part[5];
    size_t n = 0, at = 0;
    char *src;
    GLuint p;
    int i;
    part[0] = kFsrHead;
    part[1] = kFsr1A;
    part[2] = pre;
    part[3] = kFsr1;
    part[4] = mainFs;
    for (i = 0; i < 5; i++) n += strlen(part[i]) + 1;
    src = (char *)malloc(n + 1);
    if (!src) return 0;
    for (i = 0; i < 5; i++) {
        size_t k = strlen(part[i]);
        memcpy(src + at, part[i], k);
        at += k;
        src[at++] = '\n';
    }
    src[at] = 0;
    p = GlApi_Program(name, kQuadVs, src, NULL);
    free(src);
    return p;
}

static void PostUniformsGet(PostUniforms *u, GLuint p) {
    u->color = glGetUniformLocation(p, "uColor");
    u->attr = glGetUniformLocation(p, "uAttr");
    u->depth = glGetUniformLocation(p, "uDepth");
    u->size = glGetUniformLocation(p, "uSize");
    u->edge = glGetUniformLocation(p, "uEdge");
    u->fog = glGetUniformLocation(p, "uFog");
    u->s = glGetUniformLocation(p, "uS");
    u->edgeColor = glGetUniformLocation(p, "uEdgeColor");
    u->clearId = glGetUniformLocation(p, "uClearId");
    u->clearZ = glGetUniformLocation(p, "uClearZ");
    u->fogColor = glGetUniformLocation(p, "uFogColor");
    u->fogOfs = glGetUniformLocation(p, "uFogOfs");
    u->fogShift = glGetUniformLocation(p, "uFogShift");
    u->fogAlphaOnly = glGetUniformLocation(p, "uFogAlphaOnly");
    u->fogTable = glGetUniformLocation(p, "uFogTable");
    u->sample = glGetUniformLocation(p, "uSample");
}

/* The texture cache's backend (gpu_shared.h) */
static u64 GlTexCreate(int w, int h) {
    GLuint t;
    glGenTextures(1, &t);
    glBindTexture(GL_TEXTURE_2D, t);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
    glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA8, w, h, 0, GL_RGBA, GL_UNSIGNED_BYTE, NULL);
    return t;
}

static void GlTexUpload(u64 tex, int w, int h, const u32 *rgba) {
    glBindTexture(GL_TEXTURE_2D, (GLuint)tex);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}

static void GlTexDestroy(u64 tex) {
    GLuint t = (GLuint)tex;
    glDeleteTextures(1, &t);
}

static const GpuTexBackend kGlTex = { GlTexCreate, GlTexUpload, GlTexDestroy };

static BOOL MakeGl(void) {
    static const char *const polyAttribs[] = { "aPos", "aZ", "aW", "aCol", "aTc", NULL };
    static const GLenum wraps[3] = { GL_REPEAT, GL_MIRRORED_REPEAT, GL_CLAMP_TO_EDGE };
    GLuint p;
    int i;
    memset(&G, 0, sizeof G);
    GpuTex_Init(&kGlTex);
    G.polyProg = GlApi_Program("3d polygons", kPolyVs, kPolyFs, polyAttribs);
    G.clearProg = GlApi_Program("3d clear image", kQuadVs, kClearImageFs, NULL);
    G.stencilProg = GlApi_Program("3d alpha stencil", kQuadVs, kAlphaStencilFs, NULL);
    G.postProg = GlApi_Program("3d edge and fog", kQuadVs, kPostFs, NULL);
    G.composeProg = GlApi_Program("compose", kQuadVs, kComposeFs, NULL);
    G.stencilMsProg = ProgramMs("3d alpha stencil, multisampled", kAlphaStencilFs);
    G.postMsProg = ProgramMs("3d edge and fog, multisampled", kPostFs);
    G.resolveProg = GlApi_Program("3d resolve", kQuadVs, kResolveFs, NULL);
    G.fxaaProg = GlApi_Program("3d fxaa", kQuadVs, kFxaaFs, NULL);
    if (!G.polyProg || !G.clearProg || !G.stencilProg || !G.postProg || !G.composeProg || !G.stencilMsProg ||
        !G.postMsProg || !G.resolveProg || !G.fxaaProg) {
        FreeGl();
        return FALSE;
    }
    p = G.polyProg;
    G.up.size = glGetUniformLocation(p, "uSize");
    G.up.tex = glGetUniformLocation(p, "uTex");
    G.up.texFmt = glGetUniformLocation(p, "uTexFmt");
    G.up.texSize = glGetUniformLocation(p, "uTexSize");
    G.up.wrap = glGetUniformLocation(p, "uWrap");
    G.up.filter = glGetUniformLocation(p, "uFilter");
    G.up.mode = glGetUniformLocation(p, "uMode");
    G.up.highlight = glGetUniformLocation(p, "uHighlight");
    G.up.toon = glGetUniformLocation(p, "uToon");
    G.up.polyAlpha = glGetUniformLocation(p, "uPolyAlpha");
    G.up.alphaRef = glGetUniformLocation(p, "uAlphaRef");
    G.up.pass = glGetUniformLocation(p, "uPass");
    G.up.wbuf = glGetUniformLocation(p, "uWbuf");
    G.up.depthBias = glGetUniformLocation(p, "uDepthBias");
    G.up.attr = glGetUniformLocation(p, "uAttr");
    PostUniformsGet(&G.pp, G.postProg);
    PostUniformsGet(&G.ppm, G.postMsProg);
    p = G.composeProg;
    G.cp.rec = glGetUniformLocation(p, "uRec");
    G.cp.tex3d = glGetUniformLocation(p, "u3d");
    G.cp.n = glGetUniformLocation(p, "uN");
    G.cp.recSize = glGetUniformLocation(p, "uRecSize");
    G.cp.have3d = glGetUniformLocation(p, "uHave3d");
    G.cp.validW = glGetUniformLocation(p, "uValidW");
    G.cp.off = glGetUniformLocation(p, "uOff");
    G.cp.base3d = glGetUniformLocation(p, "u3dBase");
    G.cp.s3d = glGetUniformLocation(p, "u3dS");
    G.cp.cov = glGetUniformLocation(p, "u3dCov");
    G.cp.haveCov = glGetUniformLocation(p, "uCov");
    p = G.clearProg;
    G.ci.img = glGetUniformLocation(p, "uImg");
    G.ci.ofs = glGetUniformLocation(p, "uOfs");
    G.ci.s = glGetUniformLocation(p, "uS");
    G.ci.h = glGetUniformLocation(p, "uH");
    G.ci.origin = glGetUniformLocation(p, "uOrigin");
    G.ci.stencilPass = glGetUniformLocation(p, "uStencilPass");
    G.stColor = glGetUniformLocation(G.stencilProg, "uColor");
    G.stmColor = glGetUniformLocation(G.stencilMsProg, "uColor");
    G.stmSample = glGetUniformLocation(G.stencilMsProg, "uSample");
    G.rs.color = glGetUniformLocation(G.resolveProg, "uColor");
    G.rs.n = glGetUniformLocation(G.resolveProg, "uN");
    p = G.fxaaProg;
    G.fx.color = glGetUniformLocation(p, "uColor");
    G.fx.cov = glGetUniformLocation(p, "uCov");
    G.fx.haveCov = glGetUniformLocation(p, "uHaveCov");
    G.fx.size = glGetUniformLocation(p, "uSize");
    /* a driver that rejects AMD's headers in GLSL 3.3 leaves FSR 1 without effect */
    G.easuProg = ProgramFsr("fsr 1 easu", kEasuPre, kEasuMain);
    G.rcasProg = G.easuProg ? ProgramFsr("fsr 1 rcas", kRcasPre, kRcasMain) : 0;
    if (!G.easuProg || !G.rcasProg) Port_Log("OpenGL: FSR 1 not available here\n");
    if ((p = G.easuProg) != 0) {
        G.ea.color = glGetUniformLocation(p, "uColor");
        G.ea.cov = glGetUniformLocation(p, "uCov");
        G.ea.haveCov = glGetUniformLocation(p, "uHaveCov");
        G.ea.size = glGetUniformLocation(p, "uSize");
        G.ea.con[0] = glGetUniformLocation(p, "uCon0");
        G.ea.con[1] = glGetUniformLocation(p, "uCon1");
        G.ea.con[2] = glGetUniformLocation(p, "uCon2");
        G.ea.con[3] = glGetUniformLocation(p, "uCon3");
    }
    if ((p = G.rcasProg) != 0) {
        G.rc.color = glGetUniformLocation(p, "uColor");
        G.rc.cov = glGetUniformLocation(p, "uCov");
        G.rc.size = glGetUniformLocation(p, "uSize");
        G.rc.con = glGetUniformLocation(p, "uCon");
    }
    {
        GLint c = 1, z = 1;
        glGetIntegerv(GL_MAX_COLOR_TEXTURE_SAMPLES, &c);
        glGetIntegerv(GL_MAX_DEPTH_TEXTURE_SAMPLES, &z);
        G.maxSamples = c < z ? c : z;
    }

    glGenVertexArrays(1, &G.vao);
    glGenVertexArrays(1, &G.emptyVao);
    glGenBuffers(1, &G.vbo);
    glBindVertexArray(G.vao);
    glBindBuffer(GL_ARRAY_BUFFER, G.vbo);
    G.vboSize = 65536 * sizeof(GpuVtx);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)G.vboSize, NULL, GL_STREAM_DRAW);
    glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, x));
    glVertexAttribPointer(1, 1, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, z));
    glVertexAttribPointer(2, 1, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, w));
    glVertexAttribPointer(3, 3, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, r));
    glVertexAttribPointer(4, 2, GL_FLOAT, GL_FALSE, sizeof(GpuVtx), (const void *)offsetof(GpuVtx, s));
    for (i = 0; i < 5; i++) glEnableVertexAttribArray((GLuint)i);
    glBindVertexArray(0);

    glGenSamplers(9, G.samplers);
    for (i = 0; i < 9; i++) {
        glSamplerParameteri(G.samplers[i], GL_TEXTURE_MIN_FILTER, GL_LINEAR);
        glSamplerParameteri(G.samplers[i], GL_TEXTURE_MAG_FILTER, GL_LINEAR);
        glSamplerParameteri(G.samplers[i], GL_TEXTURE_WRAP_S, (GLint)wraps[i / 3]);
        glSamplerParameteri(G.samplers[i], GL_TEXTURE_WRAP_T, (GLint)wraps[i % 3]);
    }
    glGenFramebuffers(1, &G.outFbo);
    G.ready = TRUE;
    return TRUE;
}

/* The internal scale: PortConfig.internalScale, or with 0 (auto) the window's height over the tv
 * screen's 240 lines, rounded up. It is multiplied by the downsampling (PortConfig.downsample, 2 or
 * 4) as far as MAX_SCALE allows, and the presenter reduces the picture by that factor. */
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

static void Stop(void) {
    if (G.on) hw_accel_set(NULL); /* reads the 3D picture back, so GL must still be up */
    G.on = FALSE;
    Platform_SetGlCompose(NULL, NULL);
    if (G.ready) FreeGl();
    Platform_UseGl(FALSE);
}

/* PortConfig.api: 0 OpenGL, 1 Vulkan, 2 Direct3D 11. If it is not available the others are tried
 * (OpenGL, Direct3D, Vulkan), then software. sApiFailed has a bit for each that failed, cleared
 * when another is asked for, and bit 3 once the replacement was logged. */
static const char *const kApiName[3] = { "OpenGL", "Vulkan", "Direct3D" };
static unsigned sApiFailed;
static int sApiAsked = -1;

static BOOL StartGl(void) {
    if (G.on) return TRUE;
    if (!Platform_UseGl(TRUE) || !MakeGl()) {
        Platform_UseGl(FALSE);
        return FALSE;
    }
    G.scale = WantScale();
    G.filter = Port_GetTextureFilter();
    G.msaa = Port_GetConfig()->msaa;
    G.fxaa = Port_GetConfig()->fxaa;
    G.fsr = Port_GetConfig()->fsr;
    Platform_SetGlCompose(Compose, NULL);
    hw_accel_set(&kAccel);
    G.on = TRUE;
    return TRUE;
}

static void StopOthers(int api) {
#ifdef RH_VULKAN
    if (VkGpu_On() && VkGpu_On() != api) VkGpu_Stop();
#endif
    if (api != 0 && G.on) Stop();
}

static BOOL StartApi(int api) {
    StopOthers(api);
    if (api == 0) return StartGl();
#ifdef RH_VULKAN
    return VkGpu_Frame(api);
#else
    return FALSE;
#endif
}

void GlGpu_Frame(void) {
    static const int kOrder[3] = { 0, 2, 1 };
    int want = Port_GetRenderer(), api = Port_GetConfig()->api, i;
    if (api < 0 || api > 2) api = 0;
    if (want != PORT_RENDERER_HARDWARE) {
        StopOthers(-1);
        if (G.on) Stop();
        sApiFailed = 0;
        sApiAsked = -1;
        return;
    }
    if (api != sApiAsked) { /* a new choice: try again */
        sApiFailed = 0;
        sApiAsked = api;
    }
    if ((sApiFailed & (1u << api)) || !StartApi(api)) {
        BOOL ok = FALSE;
        if (!(sApiFailed & (1u << api))) {
            sApiFailed |= 1u << api;
            Port_Log("%s renderer not available\n", kApiName[api]);
        }
        for (i = 0; i < 3 && !ok; i++) {
            int a = kOrder[i];
            if (sApiFailed & (1u << a)) continue;
            ok = StartApi(a);
            if (!ok) sApiFailed |= 1u << a;
            else if (!(sApiFailed & 8u)) Port_Log("drawing with %s\n", kApiName[a]);
        }
        sApiFailed |= 8u; /* log it only once */
        if (!ok) {
            Port_Log("hardware renderer not available: software renderer\n");
            StopOthers(-1);
            Port_SetRenderer(PORT_RENDERER_SOFTWARE);
            return;
        }
    }
#ifdef RH_VULKAN
    if (VkGpu_On()) return;
#endif
    if (G.on) {
        G.scale = WantScale();
        G.filter = Port_GetTextureFilter();
        G.msaa = Port_GetConfig()->msaa;
        G.fxaa = Port_GetConfig()->fxaa;
        G.fsr = Port_GetConfig()->fsr;
        Platform_SetGlCompose(Compose, NULL);
        hw_accel_set(&kAccel);
    }
}

int GlGpu_Active(void) {
#ifdef RH_VULKAN
    if (VkGpu_On()) return PORT_RENDERER_HARDWARE;
#endif
    return G.on ? PORT_RENDERER_HARDWARE : PORT_RENDERER_SOFTWARE;
}

int GlGpu_Scale(void) {
#ifdef RH_VULKAN
    if (VkGpu_On()) return VkGpu_Scale();
#endif
    return G.on ? G.scale : 1;
}

int GlGpu_Api(void) {
#ifdef RH_VULKAN
    if (VkGpu_On()) return VkGpu_On();
#endif
    return G.on ? 0 : -1;
}

int GlGpu_Motion(void) {
#ifdef RH_VULKAN
    if (VkGpu_On()) return VkGpu_Temporal();
#endif
    return 0;
}

const char *GlGpu_Upscaler(void) {
#ifdef RH_VULKAN
    if (VkGpu_On()) return VkGpu_Upscaler();
#endif
    return G.on && G.fsr > 0 && FsrScale(G.scale) < G.scale ? "FSR 1" : "";
}

void GlGpu_Shutdown(void) {
#ifdef RH_VULKAN
    VkGpu_Shutdown();
#endif
    if (G.on || G.ready) Stop();
    GpuBatch_Free();
}
