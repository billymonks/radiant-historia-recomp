/*
 * C versions of the game's small library functions: fills and copies, the geometry FIFO's senders,
 * the sprite table's transfer and fixed-point math. Each replaces the whole function at the address
 * given with it. Arguments in r0 to r3, result in r0, the cost comes off the budget.
 *
 * To leave a call to the game's code, with nothing changed, BOOL ones return FALSE and u32 ones 0.
 * Otherwise the u32 is the address to go on at.
 */

#include "rt.h"

#define PLAIN_MAX 0x400000u /* the most rt_plain9 takes */
#define OAM_SIZE 0x800u
#define GXFIFO 0x04000400u

/* ---- blocks ---- */

/* Host memory for n bytes of RAM or sprite memory, NULL when they have to go through the bus.
 * Not for bytes: sprite memory ignores byte writes. */
static RT_NOINLINE u8 *block_span(Cpu *c, u32 a, u32 n)
{
    if (a >> 24 == 7) {
        u32 at = a % OAM_SIZE;
        return n <= OAM_SIZE - at ? hw_oam + at : NULL;
    }
    return n <= PLAIN_MAX ? rt_plain9(c, a, n) : NULL;
}

/* One element, at p when it has host memory, else at a through the bus. */
RT_INLINE u32 load(Cpu *c, const u8 *p, u32 a, u32 size)
{
    switch (size) {
    case 1: return p ? *p : m9_rd8(c, a);
    case 2: return p ? RT_LD16(p) : m9_rd16u(c, a);
    default: return p ? RT_LD32(p) : m9_rd32(c, a);
    }
}

RT_INLINE void store(Cpu *c, u8 *p, u32 a, u32 v, u32 size)
{
    switch (size) {
    case 1:
        if (p) *p = (u8)v;
        else m9_wr8(c, a, v);
        break;
    case 2:
        if (p) RT_ST16(p, (u16)v);
        else m9_wr16(c, a, v);
        break;
    default:
        if (p) RT_ST32(p, v);
        else m9_wr32(c, a, v);
    }
}

/* A block with a side that has no host memory: one function for all sizes, out of the way of
 * the loops below in the instruction cache. */
static RT_NOINLINE void copy_by_bus(Cpu *c, u8 *d, u32 dst, const u8 *s, u32 src, u32 n, u32 size)
{
    u32 i;
    for (i = 0; i < n; i += size)
        store(c, d ? d + i : NULL, dst + i, load(c, s ? s + i : NULL, src + i, size), size);
}

static RT_NOINLINE void fill_by_bus(Cpu *c, u32 dst, u32 value, u32 n, u32 size)
{
    u32 i;
    for (i = 0; i < n; i += size) store(c, NULL, dst + i, value, size);
}

/* n is at least one size. An overlap with dst above src repeats the first elements, as the
 * game's loops do: no memcpy or memmove here. */
RT_INLINE void copy(Cpu *c, u8 *d, u32 dst, const u8 *s, u32 src, u32 n, u32 size)
{
    if (!s || !d) {
        copy_by_bus(c, d, dst, s, src, n, size);
        return;
    }
    do {
        store(c, d, 0, load(c, s, 0, size), size);
        s += size;
        d += size;
    } while (n -= size);
}

RT_INLINE void fill(Cpu *c, u8 *d, u32 dst, u32 value, u32 n, u32 size)
{
    if (!d) {
        fill_by_bus(c, dst, value, n, size);
        return;
    }
    do {
        store(c, d, 0, value, size);
        d += size;
    } while (n -= size);
}

/* A fill (value, dst, bytes) or a copy (src, dst, bytes) of 2 or 4 byte elements. If the budget
 * runs out, the registers are left set up for the rest, since another thread may go on from
 * `entry`. The fixed cost is taken once, at the end. */
RT_INLINE u32 run_block(Cpu *c, u32 entry, BOOL is_fill, u32 size, u32 cost, u32 fixed_cost)
{
    if ((c->r[1] | (is_fill ? 0 : c->r[0])) & (size - 1)) return 0;

    while ((s32)c->r[2] > 0) {
        u32 left = (c->r[2] + size - 1) / size;
        u32 turn = c->budget > 0 ? (u32)(c->budget - 1) / cost + 1 : 1;
        u32 count = left < turn ? left : turn;
        u32 n = count * size;
        u32 dst = c->r[1];
        u8 *d = block_span(c, dst, n);
        u32 np;

        if (is_fill) fill(c, d, dst, c->r[0], n, size);
        else copy(c, d, dst, block_span(c, c->r[0], n), c->r[0], n, size);
        c->budget -= count * cost;
        if (count == left) break;

        if (!is_fill) c->r[0] += n;
        c->r[1] += n;
        c->r[2] -= n;
        np = rt_service(c, entry);
        if (np) return np;
    }
    c->budget -= fixed_cost;
    return c->r[14] & ~1u;
}

u32 rt_mem_fill16(Cpu *c) { return run_block(c, 0x02008DF0, TRUE, 2, 4, 6); }
u32 rt_mem_copy16(Cpu *c) { return run_block(c, 0x02008E08, FALSE, 2, 5, 7); }
u32 rt_mem_fill32(Cpu *c) { return run_block(c, 0x02008E24, TRUE, 4, 3, 5); }
u32 rt_mem_copy32(Cpu *c) { return run_block(c, 0x02008E38, FALSE, 4, 4, 6); }

/* 0x0210FDC4, 0x020A37F0 (dst, src, bytes). The result is dst, so a call for the rest of a
 * block would return the wrong one: it is done in one go, and a long one is left alone. */
u32 rt_mem_copy8(Cpu *c)
{
    u32 dst = c->r[0], src = c->r[1];
    s32 n = (s32)c->r[2];

    if (n > 4096) return 0;
    if (n > 0) {
        copy(c, rt_plain9(c, dst, n), dst, rt_plain9(c, src, n), src, n, 1);
        c->budget -= n * 5;
    }
    c->budget -= 4;
    return c->r[14] & ~1u;
}

/* ---- the geometry FIFO ---- */

/* 0x02008E50 (src, port, bytes): words to one port */
BOOL rt_gx_send32(Cpu *c)
{
    u32 src = c->r[0], bytes = c->r[2];
    u32 words = (bytes + 3) / 4;

    if (c->r[1] != GXFIFO || (src & 3) || bytes > PLAIN_MAX) return FALSE;
    if (c->budget <= (s32)(4 * words + 1)) return FALSE;
    if (words) {
        const u8 *p = rt_plain9(c, src, 4 * words);
        if (!p) return FALSE;
        gpu3d_fifo_words((const u32 *)(const void *)p, words);
    }
    c->budget -= 4 * words + 6;
    return TRUE;
}

/* 0x020055B0 (src, dst): a 4x3 matrix. Its caller, written by hand, goes on from r0. */
BOOL rt_gx_send_mtx43(Cpu *c)
{
    u32 src = c->r[0], dst = c->r[1];
    const u8 *p;

    /* every port from 0x04000400 to 0x0400043C is the same FIFO */
    if (((src | dst) & 3) || dst - GXFIFO > 0x34) return FALSE;
    p = rt_plain9(c, src, 48);
    if (!p) return FALSE;
    gpu3d_fifo_words((const u32 *)(const void *)p, 12);
    c->r[0] = src + 48;
    c->budget -= 9;
    return TRUE;
}

/* ---- the sprite table ---- */

#define OAM_MANAGER(e) (0x0216E274u + (e) * 0x540u)
#define OAM_COPY_FN(e) (0x02155E9Cu + (e) * 4u)
#define OAM_COPY_TO_B 0x02117E5Cu
#define OAM_COPY_TO_A 0x02117E70u

/* 0x02118234 (request): copies a manager's sprites and affine groups to one engine's OAM. A
 * group's four parameters are the last halfwords of four entries, which a sprite's own transfer
 * must not touch. */
BOOL rt_oam_send(Cpu *c)
{
    u32 request = c->r[0];
    const u8 *req = request & 3 ? NULL : rt_plain9(c, request, 0x18);
    const u8 *table;
    u8 *oam;
    u32 manager, copy_fn, sprite, sprites, group, last_group, groups = 0, i;

    if (!req) return FALSE;
    manager = RT_LD32(req);
    if (manager > 1 || RT_LD32(req + 0x14)) return FALSE; /* by DMA */

    copy_fn = m9_rd32(c, OAM_COPY_FN(manager));
    if (copy_fn == OAM_COPY_TO_A) oam = hw_oam;
    else if (copy_fn == OAM_COPY_TO_B) oam = hw_oam + 0x400;
    else return FALSE;

    sprite = RT_LD16(req + 4);
    sprites = (RT_LD16(req + 6) - sprite + 1) & 0xFFFF;
    group = RT_LD16(req + 0xA);
    last_group = RT_LD16(req + 0xC);
    if (RT_LD16(req + 0xE) <= last_group + 1 && group <= last_group)
        groups = (last_group - group + 1) & 0xFFFF;
    if ((sprites && sprite + sprites > 128) || (groups && group + groups > 32)) return FALSE;

    table = rt_plain9(c, OAM_MANAGER(manager) + 0x100, 0x400);
    if (!table) return FALSE;

    for (i = sprite * 8; i < (sprite + sprites) * 8; i += 8) {
        RT_ST32(oam + i, RT_LD32(table + i));
        RT_ST16(oam + i + 4, RT_LD16(table + i + 4));
    }
    for (i = group * 32 + 6; i < (group + groups) * 32; i += 8)
        RT_ST16(oam + i, RT_LD16(table + i));

    c->budget -= 70 + 39 * sprites + 114 * groups;
    return TRUE;
}

/* ---- fixed-point maths ---- */

/* num / den in 20.12, rounded to nearest from the divider's 32 fraction bits */
static u32 fx_div(u32 num, s32 den)
{
    u64 q = (u64)io_divide64((s64)((u64)num << 32), den);
    return (u32)((q + 0x80000) >> 20);
}

/* 0x02001FB0 (num, den) */
BOOL rt_fx_div(Cpu *c)
{
    c->r[0] = fx_div(c->r[0], (s32)c->r[1]);
    c->budget -= 24;
    return TRUE;
}

#define ATAN_TABLE 0x0213E394u /* s16[129]: the angles of 0/128 to 128/128 */

/* 0x02002404 (y, x): the angle, 0x10000 to the turn. It is worked out from the nearest axis,
 * which it is at most an eighth of a turn away from. */
BOOL rt_fx_atan2_idx(Cpu *c)
{
    s32 y = (s32)c->r[0], x = (s32)c->r[1];
    u32 ax = x < 0 ? 0 - (u32)x : (u32)x;
    u32 ay = y < 0 ? 0 - (u32)y : (u32)y;
    BOOL steep = ay > ax;
    u32 minor = steep ? ax : ay, major = steep ? ay : ax;
    u32 axis, angle;

    if (major == 0x80000000u) return FALSE;
    if (minor == 0) {
        angle = 0;
    } else if (minor == major) {
        angle = 0x2000;
    } else {
        const u8 *table = rt_plain9(c, ATAN_TABLE, 129 * 2);
        if (!table) return FALSE;
        angle = RT_LD16(table + 2 * (fx_div(minor, (s32)major) >> 5));
    }

    if (steep) axis = y < 0 ? 0xC000 : 0x4000;
    else axis = x < 0 ? 0x8000 : 0;
    if (((x ^ y) < 0) != steep) angle = 0 - angle;
    c->r[0] = (axis + angle) & 0xFFFF;
    c->budget -= 60;
    return TRUE;
}

/* The distance of two points (x, y, z) in the plane of x and the coordinate at `other`. The
 * root is of 4 times the square, for a last bit to round by. */
static BOOL dist(Cpu *c, u32 other)
{
    u32 a = c->r[0], b = c->r[1];
    const u8 *p, *q;
    s32 dx, dy;
    u64 square;

    if ((a | b) & 3) return FALSE;
    p = rt_plain9(c, a, 12);
    q = rt_plain9(c, b, 12);
    if (!p || !q) return FALSE;
    dx = (s32)(RT_LD32(p) - RT_LD32(q));
    dy = (s32)(RT_LD32(p + other) - RT_LD32(q + other));
    square = (u64)((s64)dx * dx) + (u64)((s64)dy * dy);
    c->r[0] = (u32)((s32)(io_sqrt64(4 * square) + 1) >> 1);
    c->budget -= 24;
    return TRUE;
}

BOOL rt_vec_dist_xy(Cpu *c) { return dist(c, 4); } /* 0x0210C28C (p, q) */
BOOL rt_vec_dist_xz(Cpu *c) { return dist(c, 8); } /* 0x0210C2F4 (p, q) */

#ifndef HW_GPU_EXTERNAL
/* 0x02001720 (eye, up, target, matrix): the PC's geometry works the camera out unrounded from
 * the vectors (hw.h, hw_mtx_lookat). The game's code then makes the DS's matrix as always. */
BOOL rt_native_lookat(Cpu *c)
{
    s32 v[3][3];
    u32 i, k;

    for (i = 0; i < 3; i++)
        for (k = 0; k < 3; k++) v[i][k] = (s32)m9_rd32(c, c->r[i] + 4 * k);
    hw_mtx_lookat(v[0], v[1], v[2]);
    return FALSE;
}
#endif
