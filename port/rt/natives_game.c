/*
 * C versions of the small game functions that draw its 2D: the textured quad, its texture, the
 * world map's coordinates and the text's glyphs. Each replaces the whole function at the address
 * given with it. Arguments in r0 to r3, the cost comes off the budget. FALSE, with nothing changed:
 * let the game's code do it.
 */

#include "rt.h"

/* Host memory for the n bytes at a game pointer, NULL when it is null, misaligned or not RAM */
static u8 *plain(Cpu *c, u32 a, u32 n, u32 align)
{
    return a && !(a & (align - 1)) ? rt_plain9(c, a, n) : NULL;
}

RT_INLINE s32 load_s16(const u8 *p) { return (s16)RT_LD16(p); }

/* ---- polygons ---- */

enum {
    GX_PUSH = 0x11,
    GX_POP = 0x12,
    GX_SCALE = 0x1B,
    GX_TRANSLATE = 0x1C,
    GX_COLOR = 0x20,
    GX_TEXCOORD = 0x22,
    GX_VTX_10 = 0x24,
    GX_TEXIMAGE_PARAM = 0x2A,
    GX_TEXPLTT_BASE = 0x2B,
    GX_BEGIN = 0x40,
    GX_END = 0x41
};

static void gx_port(Cpu *c, u32 cmd, u32 v)
{
    RT_GX_PORT(c, 0x04000400u + 4 * cmd, cmd, v);
}

/* The quad gpu3d_quad would not take: the unit square, moved and scaled */
static RT_NOINLINE void quad_by_ports(Cpu *c, const u32 *q)
{
    static const u32 corner[4] = { 0, 0x10000, 0x10040, 0x40 };
    int i;

    gx_port(c, GX_PUSH, 0);
    for (i = 0; i < 3; i++) gx_port(c, GX_TRANSLATE, q[i]);
    gx_port(c, GX_SCALE, q[3]);
    gx_port(c, GX_SCALE, q[4]);
    gx_port(c, GX_SCALE, 0x1000);
    if (!gpu3d_unit_quad_hidden()) {
        gx_port(c, GX_BEGIN, 1);
        for (i = 0; i < 4; i++) {
            gx_port(c, GX_TEXCOORD, q[5 + i]);
            gx_port(c, GX_VTX_10, corner[i]);
        }
        gx_port(c, GX_END, 0);
    }
    gx_port(c, GX_POP, 1);
}

/* The texture coordinates (12.4) of a quad's two edges along one axis. A negative size mirrors,
 * both edges then a step lower, which keeps the far one inside its texel. */
RT_INLINE void tex_edges(s32 start, s32 size, u32 *first, u32 *last)
{
    u32 from = (u32)start * 16, length = (u32)size * 16;

    if (size < 0) {
        *first = from - length - 1;
        *last = from - 1;
    } else {
        *first = from;
        *last = from + length;
    }
}

/* 0x021098AC (record): halfwords flags, u, v, w, h, x, y, depth and, with flag 0, the size to
 * draw the w by h texels in */
RT_SPRITE BOOL rt_quad_draw(Cpu *c)
{
    const u8 *rec = plain(c, c->r[0], 20, 2);
    u32 q[9], s0, s1, t0, t1;
    s32 w, h;

    if (!rec) return FALSE;
    w = load_s16(rec + 6);
    h = load_s16(rec + 8);
    tex_edges(load_s16(rec + 2), w, &s0, &s1);
    tex_edges(load_s16(rec + 4), h, &t0, &t1);
    if (RT_LD16(rec) & 1) {
        w = load_s16(rec + 16);
        h = load_s16(rec + 18);
    } else {
        if (w < 0) w = -w;
        if (h < 0) h = -h;
    }

    q[0] = (u32)load_s16(rec + 10) << 12;
    q[1] = (u32)load_s16(rec + 12) << 12;
    q[2] = (u32)load_s16(rec + 14) << 12;
    q[3] = (u32)w << 12;
    q[4] = (u32)h << 12;
    s0 &= 0xFFFF;
    s1 &= 0xFFFF;
    t0 <<= 16;
    t1 <<= 16;
    q[5] = s0 | t0;
    q[6] = s0 | t1;
    q[7] = s1 | t1;
    q[8] = s1 | t0;
    if (!gpu3d_quad(q, TRUE)) quad_by_ports(c, q);
    c->budget -= 75;
    return TRUE;
}

#define TEXTURES 0x0216012Cu /* -> record -> set, whose +0x30 -> the textures */
#define TEXTURE_SIZE 0x1Cu

/* 0x020A3BBC (index) */
BOOL rt_tex_bind(Cpu *c)
{
    static const u8 cmd[3] = { GX_TEXIMAGE_PARAM, GX_TEXPLTT_BASE, GX_COLOR };
    const u8 *p = plain(c, m9_rd32(c, TEXTURES), 4, 4);
    u32 v[3], textures, format;
    int i;

    if (p) p = plain(c, RT_LD32(p), 0x34, 4);
    if (!p) return FALSE;
    textures = RT_LD32(p + 0x30);
    p = textures ? plain(c, textures + c->r[0] * TEXTURE_SIZE, TEXTURE_SIZE, 4) : NULL;
    if (!p) return FALSE;

    format = RT_LD32(p + 0x18);
    /* coordinates through the texture matrix, colour 0 transparent */
    v[0] = 0x60000000 | format << 26 | RT_LD32(p + 0x10) << 20 | RT_LD32(p + 0x14) << 23
        | RT_LD32(p + 4) >> 3;
    v[1] = RT_LD32(p + 0xC) >> (format == 2 ? 3 : 4);
    v[2] = 0x7FFF;
    if (!gpu3d_cmds1(cmd, v, 3))
        for (i = 0; i < 3; i++) gx_port(c, cmd[i], v[i]);
    c->budget -= 34;
    return TRUE;
}

/* ---- the world map ---- */

#define MAP_VIEW 0x021600E4u

static void scale_coord(u8 *coord, u32 zoom, u32 offset)
{
    s32 scaled = (s32)((u32)load_s16(coord) * zoom) / 4096;
    RT_ST16(coord, (u16)((u32)scaled + offset));
}

/* (&x, &y): a place on the map, or with no origin a size, to the screen's pixels in place */
static BOOL map_convert(Cpu *c, BOOL origin, s32 cost)
{
    u8 *x = plain(c, c->r[0], 2, 2);
    u8 *y = plain(c, c->r[1], 2, 2);
    const u8 *view = plain(c, m9_rd32(c, MAP_VIEW), 0x70, 4);
    u32 zoom;

    if (!x || !y || !view) return FALSE;
    zoom = RT_LD32(view + 0x6C);
    scale_coord(x, zoom, origin ? RT_LD32(view + 0x44) - 0x20 : 0);
    scale_coord(y, zoom, origin ? RT_LD32(view + 0x48) + 0x14 : 0);
    c->budget -= cost;
    return TRUE;
}

BOOL rt_map_to_screen(Cpu *c) { return map_convert(c, TRUE, 32); } /* 0x020A9E38 */
BOOL rt_map_scale(Cpu *c) { return map_convert(c, FALSE, 18); }    /* 0x020A9EBC */

/* ---- text ---- */

#define GLYPH_ROWS 12
#define GLYPH_WIDTHS 0x02150008u /* s8 by code, below 0x80 */
#define LETTER_SPACING 0x02160144u
#define FONT 0x021601CCu
#define PITCH_MAX 0x10000u /* keeps a glyph's span within what rt_plain9 takes */

/* 0x020A8BA4 (canvas, x, y, code): a glyph to a bitmap of 2 bits a pixel, the leftmost lowest.
 * One that does not fit is not drawn. Pixels pushed out of the glyph's last byte are lost, as in
 * the game. */
BOOL rt_glyph_draw(Cpu *c)
{
    const u8 *canvas = plain(c, c->r[0], 0x54, 4);
    u32 x = c->r[1], y = c->r[2], code = c->r[3];
    u32 advance = 12, row_bytes = (s32)code < 0 ? 2 : 3;
    u32 pitch, shift, keep, row;
    const u8 *glyph;
    u8 *dst, *dirty;
    s32 width;

    if (!canvas) return FALSE;
    if ((s32)code < 0x80) {
        const u8 *w = plain(c, GLYPH_WIDTHS + code, 1, 1);
        if (!w) return FALSE;
        advance = (u32)(s8)*w;
    }
    advance += m9_rd32(c, LETTER_SPACING);
    width = (s32)RT_LD32(canvas + 0x18);
    if ((s32)x < 0 || (s32)(x + advance) > width || (s32)y < 0
        || (s32)(y + GLYPH_ROWS) > (s32)RT_LD32(canvas + 0x1C)) {
        c->budget -= 20;
        return TRUE;
    }

    pitch = (u32)(width >> 2);
    if (pitch > PITCH_MAX) return FALSE;
    glyph = plain(c, m9_rd32(c, FONT) + code * GLYPH_ROWS * row_bytes, GLYPH_ROWS * row_bytes, 1);
    dst = plain(c, RT_LD32(canvas + 0x10) + (x >> 2) + y * pitch, (GLYPH_ROWS - 1) * pitch + row_bytes, 1);
    dirty = plain(c, RT_LD32(canvas + 0x50) + 8 + (y >> 5) * 4, 8, 4);
    if (!glyph || !dst || !dirty) return FALSE;

    shift = (x & 3) * 2;
    keep = (1u << shift) - 1;
    for (row = 0; row < GLYPH_ROWS; row++) {
        u32 pixels = glyph[0] | (u32)glyph[1] << 8;
        if (row_bytes == 3) pixels |= (u32)glyph[2] << 16;
        pixels <<= shift;
        dst[0] = (u8)((dst[0] & keep) | pixels);
        dst[1] = (u8)(pixels >> 8);
        if (row_bytes == 3) dst[2] = (u8)(pixels >> 16);
        glyph += row_bytes;
        dst += pitch;
    }

    shift = y & 31;
    RT_ST32(dirty, RT_LD32(dirty) | 0xFFFu << shift);
    if (shift > 32 - GLYPH_ROWS) RT_ST32(dirty + 4, RT_LD32(dirty + 4) | 0xFFFu >> (32 - shift));

    c->budget -= 220 + 69 * GLYPH_ROWS * row_bytes;
    return TRUE;
}
