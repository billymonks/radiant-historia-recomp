/*
 * Host interpreter for the game's 3D model render commands (the G3D "SBC" byte code).
 *
 * Two entry points the translated code asks at a function's entry (armgen.py NATIVE):
 *
 *   rt_native_g3d_sbc  (0x0211DE34)  r0 = render state: runs its command stream to RET.
 *   rt_native_g3d_geop (0x021205EC)  r0 = command word, r1 = parameters, r2 = count: sends one
 *                                    geometry command, or adds it to the game's GE buffer.
 *
 * Nonzero: done, the translated function returns at once. Zero: declined with nothing done.
 *
 * What is done here and what is handed to the game's own code:
 *
 *   - NOP, RET, NODE, MTX, MAT, SHP, NODEDESC and POSSCALE are done here when the command
 *     table's live entry for the opcode is the ROM's handler. Any other entry (billboards,
 *     skinning, CALLDL, the map commands, an empty slot, a handler the game installed) is
 *     called as the game's loop calls it ("level 2").
 *   - A command whose callback slot is set (NODE to NODEDESC) goes to its game handler whole,
 *     which runs the callbacks itself. NOP's and RET's callbacks are called here.
 *   - Material and shape handlers other than the default ones, the material, visibility and
 *     joint blends (the default material blend is done here, calling each animation's
 *     function), the joint scale and matrix functions, the texture matrix function, the
 *     GE buffer's flush and wait, and display lists that are not plain memory, are called.
 *   - Anything that would read outside plain game memory (a missing set, an index past a
 *     dictionary, a record that is not word aligned plain memory), and a material index of 64
 *     or more whose "cached" bit would be written, is handed to the command's game handler
 *     before anything is changed.
 *
 * Geometry commands made here are held in a host queue and sent in order before every call
 * into game code and at the end. Display lists are held by address and go to the geometry
 * engine as lists (gpu3d_fifo_words); words assembled here go as plain commands.
 *
 * Built only for the Dreamcast (RT_SMALL) and the PC's check build (RT_G3D_CHECK). With
 * RT_NO_NATIVE_G3D both entries always decline.
 */
#include "rt.h"

#if (defined(RT_SMALL) || defined(RT_G3D_CHECK)) && !defined(RT_NO_NATIVE_G3D)

/* ---- game addresses (interface constants) ---- */

#define A_CMD_TABLE 0x02156070u   /* 32 command handlers, by opcode & 0x1F */
#define A_MAT_HANDLERS 0x02155F80u
#define A_SHP_HANDLERS 0x02155F90u
#define A_GLOBAL 0x021701FCu      /* +0x94 DIF_AMB, +0x98 SPE_EMI, +0x9C POLYGON_ATTR defaults */
#define A_MAT_CACHE 0x02170464u   /* one material result per material index */
#define A_GE_BUF 0x02173164u      /* GE buffer, or 0: a word count, then up to 0xC0 words */
#define A_GE_BUSY 0x02173168u     /* a display list DMA is in flight */
#define A_DL_CHANNEL 0x02145BA4u  /* display list DMA channel, all ones for none */
#define A_COLOR_MASKS 0x02144F08u /* 8 masks, by a material's three "colour given" flag bits */
#define A_PIVOT_CELLS 0x02144F28u /* 9 x 4 cell numbers, by pivot index */

#define H_NOP 0x0211E158u
#define H_RET 0x0211E180u
#define H_NODE 0x0211E1A8u
#define H_MTX 0x0211E320u
#define H_MAT 0x0211E860u
#define H_SHP 0x0211E9E4u
#define H_NODEDESC 0x0211EA84u
#define H_POSSCALE 0x0211FD3Cu
#define H_MAT_DEFAULT 0x0211E3ECu
#define H_SHP_DEFAULT 0x0211E910u
#define H_MAT_BLEND 0x0211D8E0u
#define H_SENDDL 0x02120534u
#define H_GE_FLUSH 0x021204A8u
#define H_GE_WAIT 0x02120500u

/* return addresses the game's own calls leave in lr */
#define LR_LOOP 0x0211DE68u
#define LR_NOP_CB 0x0211E170u
#define LR_RET_CB 0x0211E198u
#define LR_VIS_BLEND 0x0211E26Cu
#define LR_MAT_HANDLER 0x0211E8FCu
#define LR_MAT_BLEND 0x0211E708u
#define LR_TEX_MTX 0x0211E810u
#define LR_MAT_ANIM 0x0211D938u
#define LR_SHP_HANDLER 0x0211EA70u
#define LR_SENDDL 0x0211E990u
#define LR_JNT_BLEND 0x0211EC1Cu
#define LR_JNT_SCALE 0x0211EDE4u
#define LR_JNT_MTX 0x0211EE48u
#define LR_GEOP_FLUSH 0x02120680u
#define LR_GEOP_WAIT 0x021206A8u
#define LR_DL_FLUSH 0x02120578u

/* ---- render state (RS) layout ---- */

#define RS_SBC 0x00
#define RS_OBJ 0x04
#define RS_FLAGS 0x08
#define RS_CB_FN 0x0C
#define RS_NODE 0xAC
#define RS_MAT 0xAD
#define RS_DESC 0xAE
#define RS_MATRES 0xB0
#define RS_JNTRES 0xB4
#define RS_VISRES 0xB8
#define RS_MAT_CACHED 0xBC
#define RS_NODE_SET 0xD4
#define RS_MAT_SET 0xD8
#define RS_SHP_SET 0xDC
#define RS_POS_SCALE 0xE0
#define RS_INV_POS_SCALE 0xE4
#define RS_JNT_SCALE_FN 0xE8
#define RS_JNT_MTX_FN 0xEC
#define RS_TEX_MTX_FN 0xF0
#define RS_TMP_MATRES 0xF4
#define RS_TMP_JNTRES 0x12C
#define RS_TMP_VISRES 0x184
#define RS_SIZE 0x188

/* render state flags */
#define F_VISIBLE 0x001
#define F_TRANSPARENT 0x002
#define F_NODE_VALID 0x004
#define F_MAT_VALID 0x008
#define F_DESC_VALID 0x010
#define F_RETURN 0x020
#define F_SKIP 0x040
#define F_RECORD 0x080
#define F_NO_GE 0x100
#define F_NO_DRAW 0x200
#define F_NO_MTXCALC 0x400

/* render object fields */
#define OBJ_MAT_ANIM 0x08
#define OBJ_MAT_BLEND 0x0C
#define OBJ_JNT_ANIM 0x10
#define OBJ_JNT_BLEND 0x14
#define OBJ_VIS_ANIM 0x18
#define OBJ_VIS_BLEND 0x1C
#define OBJ_JNT_REC 0x34
#define OBJ_MAT_REC 0x38
#define OBJ_MAT_ANIM_BITS 0x3C
#define OBJ_VIS_ANIM_BITS 0x4C
#define OBJ_SPAN 0x6C /* the bit sets read as words up to index 255 */

#define MATRES_SIZE 0x38
#define JNTRES_SIZE 0x58

/* GE command ids sent from here */
#define GE_MTX_STORE 0x13u
#define GE_MTX_RESTORE 0x14u
#define GE_MTX_SCALE 0x1Bu
#define GE_MATERIAL 0x00293130u /* DIF_AMB, SPE_EMI, POLYGON_ATTR, NOP */
#define GE_TEX_PLTT 0x00002B2Au /* TEXIMAGE_PARAM, PLTT_BASE */

#define LD32(p) RT_LD32(p)
#define LD16(p) RT_LD16(p)
#define ST32(p, v) RT_ST32(p, v)

typedef struct G3 {
    Cpu *c;
    u32 rsa; /* the render state's game address */
    u8 *rs;  /* its host address: plain memory, fixed for the draw */
} G3;

/* ---- memory ---- */

/* Host address of the n bytes at game address a when all of them are plain memory (main RAM
 * or the DTCM), else NULL. */
#ifdef RT_MMU
static inline u8 *host(u32 a, u32 n)
{
    u32 o = a - 0x02000000u;
    if (o < 0x00800000u && n <= 0x00800000u - o) return RT_WIN9_PTR(a);
    return NULL;
}
#else
static HW_NOINLINE u8 *host_other(u32 a, u32 n)
{
    u32 o = a - rt_dtcm_base;
    if (o < 0x4000u && n <= 0x4000u - o) return rt_dtcm + o;
    return NULL;
}
static inline u8 *host(u32 a, u32 n)
{
    u32 o = a - 0x02000000u;
#ifdef RT_SMALL
    /* the DTCM never lies over main RAM's first 4 MB here */
    if (o < HW_MAIN_RAM_SIZE && n <= HW_MAIN_RAM_SIZE - o) return hw_main_ram + o;
#else
    if (o < HW_MAIN_RAM_SIZE && n <= HW_MAIN_RAM_SIZE - o && (a + n <= rt_dtcm_base || a >= rt_dtcm_base + 0x4000u))
        return hw_main_ram + o;
#endif
    return host_other(a, n);
}
#endif

/* as host(), for a word-aligned record */
static u8 *host_w(u32 a, u32 n) { return (a & 3) ? NULL : host(a, n); }

/* the generic accessors, for the rare paths and after game code has run */
static HW_NOINLINE u32 g_rd32(u32 a) { return RT_MEM(9, rd32)(a); }
static HW_NOINLINE u32 g_rd16(u32 a) { return RT_MEM(9, rd16u)(a); }
static HW_NOINLINE u32 g_rd8(u32 a) { return RT_MEM(9, rd8)(a); }
static HW_NOINLINE void g_wr32(u32 a, u32 v) { RT_MEM(9, wr32)(a, v); }

/* a word of the game's own data section */
#define DATA32(a) LD32(RT_RAM(a))

/* ---- the geometry command queue ---- */

#define Q_WORDS 256
#define Q_BLOCKS 32
#define Q_LIST 0x80000000u /* a block's count: sent as a display list */

static u32 q_word[Q_WORDS];
static const u32 *q_ptr[Q_BLOCKS];
static u32 q_len[Q_BLOCKS];
static u32 q_nw, q_nb;
static int q_open; /* the last block is the copies at the end of q_word: new copies join it */

static HW_NOINLINE void q_flush(void)
{
    u32 i;
    for (i = 0; i < q_nb; i++) {
        u32 n = q_len[i];
        if (n & Q_LIST) gpu3d_fifo_words(q_ptr[i], n & ~Q_LIST);
        else gpu3d_cmd_words(q_ptr[i], n);
    }
    q_nw = q_nb = 0;
    q_open = 0;
}

/* n (at most Q_WORDS) words copied */
static void q_copy(const u32 *w, u32 n)
{
    u32 i;
    if (q_nw + n > Q_WORDS || (!q_open && q_nb == Q_BLOCKS)) q_flush();
    if (!q_open) {
        q_ptr[q_nb] = q_word + q_nw;
        q_len[q_nb++] = 0;
        q_open = 1;
    }
    for (i = 0; i < n; i++) q_word[q_nw + i] = w[i];
    q_nw += n;
    q_len[q_nb - 1] += n;
}

/* n words held by address: game memory that no code changes before the next flush */
static void q_ref(const u32 *w, u32 n, u32 list)
{
    if (q_nb == Q_BLOCKS) q_flush();
    q_ptr[q_nb] = w;
    q_len[q_nb++] = n | list;
    q_open = 0;
}

/* ---- calls into game code ---- */

static HW_NOINLINE u32 gcall(Cpu *c, u32 fn, u32 lr, u32 a0, u32 a1, u32 a2, u32 a3)
{
    q_flush();
    c->r[0] = a0;
    c->r[1] = a1;
    c->r[2] = a2;
    c->r[3] = a3;
    c->r[14] = lr;
    rt_call(c, fn);
    return c->r[0];
}

/* ---- sending one command with its parameters (the game's GEOP rules) ---- */

/* The rare case: the game's GE buffer exists or a display list DMA is in flight. Command word
 * w, then k parameters from host words par (or, when par is NULL, from game address gpar).
 * Returns 1 when the command went into the game's buffer, else 0 after making room: the caller
 * then sends it directly. */
static HW_NOINLINE int geop_slow(Cpu *c, u32 w, const u32 *par, u32 gpar, u32 k)
{
    u32 buf = DATA32(A_GE_BUF), busy = DATA32(A_GE_BUSY);
    if (buf && busy) {
        u32 n = g_rd32(buf), i;
        if (n + 1 + k <= 0xC0) {
            g_wr32(buf + 4 + 4 * n, w);
            for (i = 0; i < k; i++) g_wr32(buf + 8 + 4 * (n + i), par ? par[i] : g_rd32(gpar + 4 * i));
            g_wr32(buf, n + 1 + k);
            if (k) c->budget -= (s32)(2 * k + 10);
            return 1;
        }
    }
    if (buf && g_rd32(buf)) gcall(c, H_GE_FLUSH, LR_GEOP_FLUSH, 0, 0, 0, 0);
    else if (busy) gcall(c, H_GE_WAIT, LR_GEOP_WAIT, 0, 0, 0, 0);
    return 0;
}

/* Command word blk[0] and parameters blk[1..n-1], all host words; list: blk is a display list
 * in game memory, sent by address. The GE buffer and DMA flag are the game's own words; their
 * flush and wait are taken to leave the render state and its records alone. */
static void geop(Cpu *c, const u32 *blk, u32 n, u32 list)
{
    u32 k = n - 1;
    c->budget -= 24;
    if (RT_UNLIKELY(DATA32(A_GE_BUF) | DATA32(A_GE_BUSY)) && geop_slow(c, blk[0], blk + 1, 0, k)) return;
    if (k) c->budget -= (s32)(4 * k + 6);
    if (list) q_ref(blk, n, Q_LIST);
    else q_copy(blk, n);
}

static void emit1(Cpu *c, u32 cmd, u32 v)
{
    u32 b[2];
    b[0] = cmd;
    b[1] = v;
    geop(c, b, 2, 0);
}

/* A shape's display list of n bytes at game address l. */
static void send_list(Cpu *c, u32 l, u32 n)
{
    const u32 *w = (n < 4 || (n & 3) || (l & 3)) ? NULL : (const u32 *)(void *)host(l, n);
    if (!w) {
        gcall(c, H_SENDDL, LR_SENDDL, l, n, 0, 0);
        return;
    }
    if (n < 0x100 || DATA32(A_DL_CHANNEL) == 0xFFFFFFFFu) {
        /* the list's first word as the command, the rest as its parameters */
        c->budget -= 8;
        geop(c, w, n >> 2, Q_LIST);
        return;
    }
    /* sent directly in place of the game's DMA, after the same preparation */
    c->budget -= 300;
    {
        u32 buf = DATA32(A_GE_BUF);
        if (buf && g_rd32(buf)) gcall(c, H_GE_FLUSH, LR_DL_FLUSH, 0, 0, 0, 0);
        else if (DATA32(A_GE_BUSY)) gcall(c, H_GE_WAIT, LR_GEOP_WAIT, 0, 0, 0, 0);
    }
    q_ref(w, n >> 2, Q_LIST);
}

/* ---- resource lookups ---- */

/* Game address of record idx of the dictionary at set + dofs (entry offsets are from set), or
 * 0 when the set is missing, idx is past the count or the dictionary is not plain memory. */
static u32 lookup(u32 set, u32 dofs, u32 idx)
{
    u32 d = set + dofs, e;
    const u8 *p;
    if (!set || (d & 1) || !(p = host(d, 8)) || idx >= p[1]) return 0;
    e = d + LD16(p + 6);
    if ((e & 1) || !(p = host(e, 2))) return 0;
    e += 4 + LD16(p) * idx;
    if (!(p = host_w(e, 4))) return 0;
    return set + LD32(p);
}

/* ---- texture matrices ---- */

#define H_TEX_MTX_2 0x02124418u /* texture matrix function for texMtxMode 2 */

static s32 fxm(s32 a, s32 b) { return (s32)(((s64)a * b) >> 12); }

static int small22(s32 v) { return (u32)(v + 0x400000) < 0x800000u; }

/* The texture matrix of texMtxMode 2 for material result rr, as the game's function makes it
 * (worked out by observation): scale and rotation about the texture's centre, then the
 * translation, in texels of the original width W and height H, rows scaled by magW and magH.
 * Sent as MTX_MODE 3, a 4x4 load (result flag 0x08) or multiply (0x10 alone), MTX_MODE 2.
 * 0: a case not covered (sizes or values out of the observed range, the game's GE buffer in
 * use): the game's function is to be called. */
static HW_NOINLINE int tex_mtx_2(Cpu *c, const u8 *rr)
{
    u32 f = LD32(rr), w = LD16(rr + 0x2C), h = LD16(rr + 0x2E), b[19], i;
    s32 sS = 0x1000, sT = 0x1000, sn = 0, cs = 0x1000, tS = 0, tT = 0;
    s32 mW = (s32)LD32(rr + 0x30), mH = (s32)LD32(rr + 0x34), a, s, d, u, rH, rW;
    if (!(f & 2)) {
        sn = (s16)LD16(rr + 0x20);
        cs = (s16)LD16(rr + 0x22);
    }
    if (!(f & 1)) {
        sS = (s32)LD32(rr + 0x18);
        sT = (s32)LD32(rr + 0x1C);
    }
    if (!(f & 4)) {
        tS = (s32)LD32(rr + 0x24);
        tT = (s32)LD32(rr + 0x28);
    }
    if (w - 1 >= 1024u || h - 1 >= 1024u || !small22(sS) || !small22(sT) || !small22(tS) || !small22(tT) ||
        !small22(mW) || !small22(mH) || (DATA32(A_GE_BUF) | DATA32(A_GE_BUSY)))
        return 0;
    a = fxm(sS, cs);
    s = fxm(sS, sn);
    d = fxm(sT, cs);
    u = fxm(sT, sn);
    rH = (s32)(((h << 12) + (w >> 1)) / w);
    rW = (s32)(((w << 12) + (h >> 1)) / h);
    for (i = 0; i < 19; i++) b[i] = 0;
    b[0] = (f & 8) ? 0x00101610u : 0x00101810u;
    b[1] = 3;
    b[2] = (u32)fxm(a, mW);
    b[3] = (u32)fxm((s32)((u32)u * (u32)rH) >> 12, mW);
    b[6] = (u32)fxm((s32)((u32)-s * (u32)rW) >> 12, mH);
    b[7] = (u32)fxm(d, mH);
    b[14] = (u32)fxm((s32)((s64)(0x1000 - a) * w * 8 + (s64)s * h * 8 +
                           ((-(s64)tS * a * w * 16 - (s64)tT * s * h * 16) >> 12)), mW);
    b[15] = (u32)fxm((s32)((s64)(0x1000 - d) * h * 8 - (s64)u * w * 8 +
                           (((s64)tT * d * h * 16 - (s64)tS * u * w * 16) >> 12)), mH);
    b[17] = 0x1000;
    b[18] = 2;
    c->budget -= 24 + 4 * 18 + 6 + 120;
    q_copy(b, 19);
    return 1;
}


/* ---- the commands ---- */

static void advance(const G3 *x, u32 n) { ST32(x->rs + RS_SBC, LD32(x->rs + RS_SBC) + n); }

/* operand i of the current command, read from the SBC pointer as it is now */
static u32 operand(const G3 *x, u32 i) { return g_rd8(LD32(x->rs + RS_SBC) + i); }

static void cmd_nop(G3 *x)
{
    u32 fn = LD32(x->rs + RS_CB_FN);
    x->c->budget -= 9;
    if (fn) gcall(x->c, fn, LR_NOP_CB, x->rsa, fn, 0, 0);
    advance(x, 1);
}

static void cmd_ret(G3 *x)
{
    u32 fn = LD32(x->rs + RS_CB_FN + 4);
    x->c->budget -= 9;
    if (fn) gcall(x->c, fn, LR_RET_CB, x->rsa, fn, 0, 0);
    ST32(x->rs + RS_FLAGS, LD32(x->rs + RS_FLAGS) | F_RETURN);
}

static void cmd_posscale(G3 *x, u32 opt)
{
    u8 *rs = x->rs;
    x->c->budget -= 10;
    if (!(LD32(rs + RS_FLAGS) & (F_NO_GE | F_NO_DRAW))) {
        u32 b[4], s = LD32(rs + (opt ? RS_INV_POS_SCALE : RS_POS_SCALE));
        b[0] = GE_MTX_SCALE;
        b[1] = b[2] = b[3] = s;
        geop(x->c, b, 4, 0);
    }
    advance(x, 1);
}

static void cmd_mtx(G3 *x, const u8 *p)
{
    u32 fl = LD32(x->rs + RS_FLAGS);
    x->c->budget -= 14;
    if ((fl & (F_NO_DRAW | F_VISIBLE)) == F_VISIBLE) {
        x->c->budget -= 12;
        if (!(fl & F_NO_GE)) emit1(x->c, GE_MTX_RESTORE, p[1]);
    }
    advance(x, 2);
}

/* 1: hand the command to the game, nothing done */
static int cmd_node(G3 *x, const u8 *p)
{
    u8 *rs = x->rs;
    Cpu *c = x->c;
    u32 fl = LD32(rs + RS_FLAGS), n, anim, vis;
    const u8 *o;
    if (fl & F_NO_DRAW) {
        advance(x, 3);
        return 0;
    }
    if (!(o = host_w(LD32(rs + RS_OBJ), OBJ_SPAN))) return 1;
    c->budget -= 30;
    n = p[1];
    rs[RS_NODE] = (u8)n;
    ST32(rs + RS_FLAGS, fl | F_NODE_VALID);
    ST32(rs + RS_VISRES, x->rsa + RS_TMP_VISRES);
    anim = LD32(o + OBJ_VIS_ANIM);
    if (anim && (LD32(o + OBJ_VIS_ANIM_BITS + 4 * (n >> 5)) >> (n & 31) & 1)) {
        u32 fn = LD32(o + OBJ_VIS_BLEND);
        c->budget -= 8;
        if (!gcall(c, fn, LR_VIS_BLEND, LD32(rs + RS_VISRES), anim, n, fn))
            g_wr32(LD32(rs + RS_VISRES), operand(x, 2) & 1);
        vis = g_rd32(LD32(rs + RS_VISRES));
    } else {
        vis = p[2] & 1;
        ST32(rs + RS_TMP_VISRES, vis);
    }
    fl = LD32(rs + RS_FLAGS);
    ST32(rs + RS_FLAGS, vis ? fl | F_VISIBLE : fl & ~F_VISIBLE);
    advance(x, 3);
    return 0;
}

#define H_TEX_SRT_ANIM 0x02122E70u /* texture SRT animation function */

/* One channel of a texture SRT animation track at frame f: a constant fx32 (flags 0x3000) or
 * one fx16 a frame (0x1000). 0 in *ok for anything else. */
static s32 srt_channel(const u8 *ch, u32 blk, u32 f, int *ok)
{
    u32 fl = LD16(ch + 2), v = LD32(ch + 4);
    const u8 *p;
    if (f >= LD16(ch)) *ok = 0;
    if (fl == 0x3000) return (s32)v;
    if (fl == 0x1000 && (p = host(blk + v + 2 * f, 2)) && !((blk + v) & 1)) return (s16)LD16(p);
    *ok = 0;
    return 0;
}

/* The texture SRT animation function for material result rr and animation object anim, track
 * idx, in the cases seen worked out by observation: a whole frame, a ratio of 1.0, scale and
 * translation channels constant or one fx16 a frame, the rotation constant. The values go into
 * the result's texture SRT fields; a part that is the identity is flagged instead (result flags
 * 0x01 scale one, 0x02 rotation zero, 0x04 translation zero) and its fields are left alone;
 * 0x08 is set and the texture coordinate transform (TEXIMAGE_PARAM bits 30-31) becomes 1.
 * 0: another case, nothing written: the game's function is to be called. */
static HW_NOINLINE int tex_srt_anim(u8 *rr, u32 anim, u32 idx)
{
    const u8 *o = host_w(anim, 12), *h, *e, *tr;
    u32 blk, fr, f, rot, fl;
    s32 sS, sT, tS, tT;
    int ok = 1;
    if (!o || LD32(o + 4) != 0x1000) return 0;
    fr = LD32(o);
    blk = LD32(o + 8);
    if ((fr & 0x80000FFFu) || !(h = host_w(blk, 16)) || idx >= h[9]) return 0;
    f = fr >> 12;
    if (f >= LD16(h + 4) || !(e = host(blk + 8 + LD16(h + 14), 4)) || ((blk + LD16(h + 14)) & 1)) return 0;
    if (!(tr = host_w(blk + 8 + LD16(h + 14) + 4 + LD16(e) * idx, 0x28))) return 0;
    if (LD16(tr + 0x12) != 0x2000 || f >= LD16(tr + 0x10)) return 0;
    rot = LD32(tr + 0x14);
    sS = srt_channel(tr, blk, f, &ok);
    sT = srt_channel(tr + 0x08, blk, f, &ok);
    tS = srt_channel(tr + 0x18, blk, f, &ok);
    tT = srt_channel(tr + 0x20, blk, f, &ok);
    if (!ok) return 0;
    fl = (LD32(rr) & ~7u) | 8;
    if (sS == 0x1000 && sT == 0x1000) fl |= 1;
    else {
        ST32(rr + 0x18, (u32)sS);
        ST32(rr + 0x1C, (u32)sT);
    }
    if (rot == 0x10000000u) fl |= 2;
    else ST32(rr + 0x20, rot);
    if (!tS && !tT) fl |= 4;
    else {
        ST32(rr + 0x24, (u32)tS);
        ST32(rr + 0x28, (u32)tT);
    }
    ST32(rr, fl);
    ST32(rr + 0x10, (LD32(rr + 0x10) & 0x3FFFFFFFu) | 0x40000000u);
    return 1;
}

/* The default material blend in host code: each animation in the chain that has data for
 * material m, and is not disabled, gets its function called. */
static HW_NOINLINE void mat_blend(Cpu *c, u32 res, u8 *rr, u32 anim, u32 m)
{
    c->budget -= 8;
    while (anim) {
        c->budget -= 9;
        if (m < g_rd8(anim + 0x19)) {
            u32 e = g_rd16(anim + 0x1A + 2 * m), fn = g_rd32(anim + 0x0C);
            if ((e & 0x300) == 0x100 && fn) {
                c->budget -= 8;
                if (fn == H_TEX_SRT_ANIM && tex_srt_anim(rr, anim, e & 0xFF)) c->budget -= 117;
                else gcall(c, fn, LR_MAT_ANIM, res, anim, e & 0xFF, fn);
            }
        }
        anim = g_rd32(anim + 0x10);
    }
}

/* the default material handler, for the record at host address r and material m */
static int mat_default(G3 *x, u32 opt, const u8 *r, u32 m)
{
    u8 *rs = x->rs;
    Cpu *c = x->c;
    u32 fl = LD32(rs + RS_FLAGS), recs, res, anim, has_anim, compute = 1, mark = 0, pa;
    u8 *bits = rs + RS_MAT_CACHED + 4 * (m >> 5), *rr;
    u32 bit = 1u << (m & 31);
    const u8 *o = host_w(LD32(rs + RS_OBJ), OBJ_SPAN);
    if (!o) return 1;

    /* where the result is, and whether it is worked out */
    recs = LD32(o + OBJ_MAT_REC);
    if (recs && !(fl & F_RECORD)) {
        res = recs + m * MATRES_SIZE; /* played back */
        compute = 0;
    } else if ((opt == 0x20 || opt == 0x40) && (LD32(bits) & bit)) {
        res = (recs ? recs : A_MAT_CACHE) + m * MATRES_SIZE; /* cached in this draw */
        compute = 0;
    } else if (recs) {
        res = recs + m * MATRES_SIZE; /* recorded */
        mark = 1;
    } else if (opt == 0x40) {
        res = A_MAT_CACHE + m * MATRES_SIZE; /* cache filled */
        mark = 1;
    } else {
        res = x->rsa + RS_TMP_MATRES;
    }
    if ((mark && m >= 64) || !(rr = host_w(res, MATRES_SIZE))) return 1;
    anim = LD32(o + OBJ_MAT_ANIM);
    has_anim = anim && (LD32(o + OBJ_MAT_ANIM_BITS + 4 * (m >> 5)) >> (m & 31) & 1);

    ST32(rs + RS_FLAGS, fl | F_MAT_VALID);
    rs[RS_MAT] = (u8)m;
    ST32(rs + RS_MATRES, x->rsa + RS_TMP_MATRES);
    c->budget -= 20;
    if (mark) ST32(bits, LD32(bits) | bit);

    if (compute) {
        u32 f = LD16(r + 0x1E), rf = f & 0x20; /* wireframe: the same bit in the result */
        u32 m1 = DATA32(A_COLOR_MASKS + 4 * ((f >> 6) & 7));
        u32 m2 = DATA32(A_COLOR_MASKS + 4 * ((f >> 9) & 7));
        u32 pm = LD32(r + 0x10);
        const u8 *g = RT_RAM(A_GLOBAL);
        c->budget -= 50;
        ST32(rr + 0x04, (LD32(g + 0x94) & ~m1) | (LD32(r + 0x04) & m1));
        ST32(rr + 0x08, (LD32(g + 0x98) & ~m2) | (LD32(r + 0x08) & m2));
        ST32(rr + 0x0C, (LD32(g + 0x9C) & ~pm) | (LD32(r + 0x0C) & pm));
        ST32(rr + 0x10, LD32(r + 0x14));
        ST32(rr + 0x14, LD16(r + 0x1C));
        if (f & 1) {
            /* texture SRT: the present fields are packed, absent ones leave the old values */
            const u8 *s = r + 0x2C;
            c->budget -= 25;
            if (f & 2) rf |= 0x01;
            else {
                ST32(rr + 0x18, LD32(s));
                ST32(rr + 0x1C, LD32(s + 4));
                s += 8;
            }
            if (f & 4) rf |= 0x02;
            else {
                ST32(rr + 0x20, LD32(s)); /* sin, cos */
                s += 4;
            }
            if (f & 8) rf |= 0x04;
            else {
                ST32(rr + 0x24, LD32(s));
                ST32(rr + 0x28, LD32(s + 4));
            }
            rf |= 0x08;
        }
        ST32(rr, rf);
        if (has_anim) {
            u32 fn = LD32(o + OBJ_MAT_BLEND);
            if (fn == H_MAT_BLEND) mat_blend(c, res, rr, anim, m);
            else gcall(c, fn, LR_MAT_BLEND, res, anim, m, fn);
        }
        if (LD32(rr) & 0x18) {
            ST32(rr + 0x2C, LD32(r + 0x20)); /* original width, height */
            ST32(rr + 0x30, LD32(r + 0x24));
            ST32(rr + 0x34, LD32(r + 0x28));
        }
    }
    ST32(rs + RS_MATRES, res);

    /* sending */
    pa = LD32(rr + 0x0C);
    if (!(pa & 0x001F0000u)) {
        ST32(rs + RS_FLAGS, LD32(rs + RS_FLAGS) | F_TRANSPARENT);
    } else {
        if (LD32(rr) & 0x20) {
            pa &= ~0x001F0000u; /* wireframe: the stored result keeps alpha 0 from now on */
            ST32(rr + 0x0C, pa);
        }
        fl = LD32(rs + RS_FLAGS) & ~F_TRANSPARENT;
        ST32(rs + RS_FLAGS, fl);
        if (!(fl & F_NO_GE)) {
            u32 b[7];
            b[0] = GE_MATERIAL;
            b[1] = LD32(rr + 0x04);
            b[2] = LD32(rr + 0x08);
            b[3] = pa;
            b[4] = GE_TEX_PLTT;
            b[5] = LD32(rr + 0x10);
            b[6] = LD32(rr + 0x14);
            geop(c, b, 7, 0);
            if (LD32(rr) & 0x18) {
                u32 fn = LD32(rs + RS_TEX_MTX_FN);
                if (fn != H_TEX_MTX_2 || !tex_mtx_2(c, rr)) gcall(c, fn, LR_TEX_MTX, res, fn, 0, 0);
            }
        }
    }
    advance(x, 2);
    return 0;
}

static int cmd_mat(G3 *x, const u8 *p, u32 opt)
{
    u8 *rs = x->rs;
    u32 fl = LD32(rs + RS_FLAGS), m = p[1], rec, h;
    const u8 *r;
    x->c->budget -= 12;
    if ((fl & F_NO_DRAW) || ((fl & (F_VISIBLE | F_MAT_VALID)) == F_MAT_VALID && m == rs[RS_MAT])) {
        advance(x, 2);
        return 0;
    }
    rec = lookup(LD32(rs + RS_MAT_SET), 4, m);
    if (!rec || !(r = host_w(rec, 0x40))) return 1;
    h = DATA32(A_MAT_HANDLERS + 4 * LD16(r));
    if (h == H_MAT_DEFAULT) {
        if (mat_default(x, opt, r, m)) return 1;
        x->c->budget -= 16;
        return 0;
    }
    x->c->budget -= 16;
    gcall(x->c, h, LR_MAT_HANDLER, x->rsa, opt, rec, m);
    advance(x, 2);
    return 0;
}

static int cmd_shp(G3 *x, const u8 *p, u32 opt)
{
    u8 *rs = x->rs;
    Cpu *c = x->c;
    u32 fl = LD32(rs + RS_FLAGS), s = p[1], rec, h;
    const u8 *r;
    c->budget -= 10;
    if ((fl & (F_NO_DRAW | F_TRANSPARENT | F_VISIBLE)) != F_VISIBLE) {
        advance(x, 2);
        return 0;
    }
    rec = lookup(LD32(rs + RS_SHP_SET), 0, s);
    if (!rec || !(r = host_w(rec, 0x10))) return 1;
    h = DATA32(A_SHP_HANDLERS + 4 * LD16(r));
    c->budget -= 16;
    if (h != H_SHP_DEFAULT) {
        gcall(c, h, LR_SHP_HANDLER, x->rsa, opt, rec, s);
    } else {
        c->budget -= 14;
        if (!(fl & F_NO_GE)) send_list(c, rec + LD32(r + 0x08), LD32(r + 0x0C));
    }
    advance(x, 2);
    return 0;
}

/* a node record's rotation is a pivot whose cells all lie in the 3x3 */
static int pivot_ok(const u8 *r)
{
    u32 f = LD16(r), pv;
    const u8 *t;
    if ((f & 0xA) != 0x8) return 1;
    pv = (f >> 4) & 0xF;
    if (pv > 8) return 0;
    t = RT_RAM(A_PIVOT_CELLS + 4 * pv);
    return t[0] < 9 && t[1] < 9 && t[2] < 9 && t[3] < 9;
}

/* Joint result jp (game address j) from node record r (game address rec); returns the game
 * address where the scale data starts. */
static u32 joint_build(Cpu *c, u8 *jp, u32 rec, const u8 *r)
{
    u32 f = LD16(r), jf = LD32(jp), d = 4;
    s32 *cell = (s32 *)(void *)(jp + 0x28);
    c->budget -= 30;
    if (f & 1) jf |= 0x04;
    else {
        ST32(jp + 0x4C, LD32(r + 4));
        ST32(jp + 0x50, LD32(r + 8));
        ST32(jp + 0x54, LD32(r + 12));
        d += 12;
    }
    if (f & 2) {
        jf |= 0x02; /* identity: the cells are left as they are */
    } else if (f & 8) {
        const u8 *t = RT_RAM(A_PIVOT_CELLS + 4 * ((f >> 4) & 0xF));
        s32 a = (s16)LD16(r + d), b = (s16)LD16(r + d + 2);
        int i;
        c->budget -= 30;
        for (i = 0; i < 9; i++) cell[i] = 0;
        cell[(f >> 4) & 0xF] = (f & 0x100) ? -0x1000 : 0x1000;
        cell[t[0]] = a;
        cell[t[1]] = b;
        cell[t[2]] = (f & 0x200) ? -b : b;
        cell[t[3]] = (f & 0x400) ? -a : a;
        d += 4;
    } else {
        int i;
        c->budget -= 20;
        cell[0] = (s16)LD16(r + 2);
        for (i = 0; i < 8; i++) cell[i + 1] = (s16)LD16(r + d + 2 * i);
        d += 16;
    }
    ST32(jp, jf);
    return rec + d;
}

static int cmd_nodedesc(G3 *x, const u8 *p, u32 opt)
{
    u8 *rs = x->rs;
    Cpu *c = x->c;
    u32 fl = LD32(rs + RS_FLAGS), n = p[1], store = (opt == 0x20 || opt == 0x60);
    u32 len = 4 + ((opt == 0x20 || opt == 0x40) ? 1 : opt == 0x60 ? 2 : 0);
    u32 rec, recs, j, play;
    const u8 *o, *r;
    u8 *jp;
    c->budget -= 16;
    if (fl & F_NO_MTXCALC) {
        /* the matrices are in the stack already: reload the one this node would store */
        rs[RS_DESC] = (u8)n;
        ST32(rs + RS_FLAGS, fl | F_DESC_VALID);
        if (store && !(fl & F_NO_GE)) emit1(c, GE_MTX_RESTORE, p[4]);
        advance(x, len);
        return 0;
    }
    if (!(o = host_w(LD32(rs + RS_OBJ), OBJ_SPAN))) return 1;
    rec = lookup(LD32(rs + RS_NODE_SET), 0, n);
    if (!rec || !(r = host_w(rec, 0x20)) || !pivot_ok(r)) return 1;
    recs = LD32(o + OBJ_JNT_REC);
    j = recs ? recs + n * JNTRES_SIZE : x->rsa + RS_TMP_JNTRES;
    play = recs && !(fl & F_RECORD);
    if (!(jp = host_w(j, JNTRES_SIZE))) return 1;

    rs[RS_DESC] = (u8)n;
    fl |= F_DESC_VALID;
    ST32(rs + RS_FLAGS, fl);
    if ((opt == 0x40 || opt == 0x60) && !(fl & F_NO_GE)) emit1(c, GE_MTX_RESTORE, p[opt == 0x40 ? 4 : 5]);
    ST32(rs + RS_JNTRES, x->rsa + RS_TMP_JNTRES);
    if (!play) {
        u32 anim = LD32(o + OBJ_JNT_ANIM), done = 0;
        ST32(jp, 0);
        if (anim) {
            u32 fn = LD32(o + OBJ_JNT_BLEND);
            done = gcall(c, fn, LR_JNT_BLEND, j, anim, n, fn);
            if (!done) {
                /* the node set is read again after the game's code */
                rec = lookup(LD32(rs + RS_NODE_SET), 0, n);
                r = rec ? host_w(rec, 0x20) : NULL;
                if (!r || !pivot_ok(r)) done = 1; /* unusable now: J stays as the blend left it */
            }
        }
        if (!done) {
            u32 d = joint_build(c, jp, rec, r), fn = LD32(rs + RS_JNT_SCALE_FN);
            gcall(c, fn, LR_JNT_SCALE, j, d, LD32(rs + RS_SBC), LD16(r));
        }
    }
    ST32(rs + RS_JNTRES, j);
    if (!(LD32(rs + RS_FLAGS) & F_NO_GE)) {
        u32 fn = LD32(rs + RS_JNT_MTX_FN);
        gcall(c, fn, LR_JNT_MTX, LD32(rs + RS_JNTRES), fn, 0, 0);
    }
    ST32(rs + RS_JNTRES, 0);
    if (store && !(LD32(rs + RS_FLAGS) & F_NO_GE)) emit1(c, GE_MTX_STORE, operand(x, 4));
    advance(x, len);
    return 0;
}

/* the covered commands' handlers, by index; 0 where the command is handed to the game */
static const u32 k_handler[16] = {
    H_NOP, H_RET, H_NODE, H_MTX, H_MAT, H_SHP, H_NODEDESC, 0, 0, 0, 0, H_POSSCALE, 0, 0, 0, 0,
};

/* one command */
static void step(G3 *x)
{
    u8 *rs = x->rs;
    u32 sbc, op, k, h, opt;
    const u8 *p;
    ST32(rs + RS_FLAGS, LD32(rs + RS_FLAGS) & ~F_SKIP);
    x->c->budget -= 11;
    sbc = LD32(rs + RS_SBC);
    p = host(sbc, 6);
    op = p ? p[0] : g_rd8(sbc);
    k = op & 0x1F;
    opt = op & 0xE0;
    h = DATA32(A_CMD_TABLE + 4 * k);
    if (p && k < 16 && h == k_handler[k] && h) {
        /* a callback set for NODE to NODEDESC: the game's handler runs them */
        if (!(k - 2u <= 4u && LD32(rs + RS_CB_FN + 4 * k))) {
            switch (k) {
            case 0x00: cmd_nop(x); return;
            case 0x01: cmd_ret(x); return;
            case 0x02: if (!cmd_node(x, p)) return; break;
            case 0x03: cmd_mtx(x, p); return;
            case 0x04: if (!cmd_mat(x, p, opt)) return; break;
            case 0x05: if (!cmd_shp(x, p, opt)) return; break;
            case 0x06: if (!cmd_nodedesc(x, p, opt)) return; break;
            default: cmd_posscale(x, opt); return;
            }
        }
    }
    gcall(x->c, h, LR_LOOP, x->rsa, opt, h, op);
}

BOOL(rt_native_g3d_sbc)(Cpu *c)
{
    G3 x;
    u32 lr = c->r[14], rsa = c->r[0];
    u8 *rs = host_w(rsa, RS_SIZE);
    if (!rs) return 0;
    x.c = c;
    x.rsa = rsa;
    x.rs = rs;
    if (rt_tv_no_world && !(LD32(rs + RS_FLAGS) & F_RECORD)) {
        /* the world is out of the tv's view: nothing drawn would be kept */
        u32 i, any = 0;
        for (i = 0; i < 32; i++) any |= LD32(rs + RS_CB_FN + 4 * i);
        if (!any) {
            ST32(rs + RS_FLAGS, LD32(rs + RS_FLAGS) | F_RETURN);
            c->budget -= 40;
            return 1;
        }
    }
    do step(&x);
    while (!(LD32(rs + RS_FLAGS) & F_RETURN));
    q_flush();
    c->r[14] = lr;
    return 1;
}

BOOL(rt_native_g3d_geop)(Cpu *c)
{
    u32 w = c->r[0], gpar = c->r[1], k = c->r[2], lr = c->r[14];
    const u32 *par;
    if (k > 0x10000u) return 0;
    par = k ? (const u32 *)(void *)host_w(gpar, 4 * k) : NULL;
    c->budget -= 24;
    if (!(RT_UNLIKELY(DATA32(A_GE_BUF) | DATA32(A_GE_BUSY)) && geop_slow(c, w, par, gpar, k))) {
        /* the command word and its parameters as one block: a block that ends inside a
         * command leaves the engine to take the rest word by word */
        u32 b[64], n = 1, i = 0;
        if (k) c->budget -= (s32)(4 * k + 6);
        if (q_nb) q_flush();
        b[0] = w;
        for (;;) {
            for (; i < k && n < 64; i++) b[n++] = par ? par[i] : g_rd32(gpar + 4 * i);
            gpu3d_cmd_words(b, n);
            if (i >= k) break;
            n = 0;
        }
    }
    c->r[14] = lr;
    return 1;
}

#else /* not built: the translated code runs */

BOOL(rt_native_g3d_sbc)(Cpu *c)
{
    (void)c;
    return 0;
}

BOOL(rt_native_g3d_geop)(Cpu *c)
{
    (void)c;
    return 0;
}

#endif
