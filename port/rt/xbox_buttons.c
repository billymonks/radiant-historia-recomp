/*
 * Relabels the game's X and Y buttons for Xbox and Dreamcast pads (PORT_XBOX_BUTTONS; on the PC
 * also the xbox_buttons setting).
 *
 * The game's X is the top button, labelled Y on these pads, and its Y the left one, labelled X.
 * This redraws the letters in the badges and changes "Y Button" to "X Button" in the tutorials. In
 * battle the buttons go by their labels (gPortXYByLabel), so battle badges stay, except the skip
 * badge of battle dialogue.
 *
 * The changes are a list of bytes that boot.c lays over the ROM. A badge is only changed if it
 * shows the expected letter.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port/databin.h"
#include "rt_internal.h"

#ifdef PORT_XBOX_BUTTONS

typedef struct {
    u32 off;
    u8 val;
} RomByte;

#define MAX_BYTES 2048
static RomByte g_bytes[MAX_BYTES];
static int g_count;

static u32 rd32(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }
static u32 rd16(const u8 *p) { return p[0] | (p[1] << 8); }

static void add_byte(u32 off, u8 val)
{
    if (g_count < MAX_BYTES) {
        g_bytes[g_count].off = off;
        g_bytes[g_count].val = val;
        g_count++;
    }
}

/* Records every byte of buf that differs from orig, both read from the image at off. */
static void add_diff(u32 off, const u8 *orig, const u8 *buf, u32 len)
{
    u32 i;
    for (i = 0; i < len; i++)
        if (orig[i] != buf[i]) add_byte(off + i, buf[i]);
}

/* ---- the cartridge's file system: finds dir/file, such as Data/Data.bin ---- */

static BOOL nitro_find(const char *dir, const char *file, u32 *start, u32 *size)
{
    u8 h[0x50], e[8], name[128];
    u32 fnt, fat, sub, id, pos, want = 0;
    BOOL inDir = FALSE;
    boot_rom_read(h, 0, sizeof h);
    fnt = rd32(h + 0x40);
    fat = rd32(h + 0x48);
    for (;;) {
        u32 dirId = want ? want & 0xFFF : 0;
        boot_rom_read(e, fnt + dirId * 8, 8);
        sub = rd32(e);
        id = rd16(e + 4);
        pos = fnt + sub;
        want = 0;
        for (;;) {
            u8 len;
            boot_rom_read(&len, pos++, 1);
            if (len == 0) return FALSE;
            boot_rom_read(name, pos, len & 0x7F);
            name[len & 0x7F] = 0;
            pos += len & 0x7F;
            if (len & 0x80) {
                u8 d[2];
                boot_rom_read(d, pos, 2);
                pos += 2;
                if (!inDir && strcmp((char *)name, dir) == 0) {
                    want = rd16(d);
                    break;
                }
            } else {
                if (inDir && strcmp((char *)name, file) == 0) {
                    u8 f[8];
                    boot_rom_read(f, fat + id * 8, 8);
                    *start = rd32(f);
                    *size = rd32(f + 4) - *start;
                    return TRUE;
                }
                id++;
            }
        }
        if (!want) return FALSE;
        inDir = TRUE;
    }
}

static PortDataIndex g_index;
static u8 *g_idx;
static u32 g_bin, g_binSize;

/* ROM offset and size of a file in Data.bin. */
static BOOL data_file(const char *path, u32 *off, u32 *size)
{
    u32 o, s;
    if (!PortDataIndex_Lookup(&g_index, path, &o, &s) || o > g_binSize || s > g_binSize - o) return FALSE;
    *off = g_bin + o;
    *size = s;
    return TRUE;
}

/* ROM offset and size of a member of a texture .pak, a list of { char name[0xFC]; u32 size;
 * data } with every entry on a 0x40 boundary. Names can repeat (the skip badge's normal and
 * pressed pictures share one); nth selects which. */
static BOOL pak_member(u32 pak, u32 pakSize, const char *member, int nth, u32 *off, u32 *size)
{
    u32 pos = 0;
    while (pos + 0x100 <= pakSize) {
        u8 head[0x100];
        u32 s;
        boot_rom_read(head, pak + pos, sizeof head);
        head[0xFB] = 0;
        s = rd32(head + 0xFC);
        if (head[0] == 0 || s > pakSize - pos - 0x100) return FALSE;
        if (strcmp((char *)head, member) == 0 && nth-- == 0) {
            *off = pak + pos + 0x100;
            *size = s;
            return TRUE;
        }
        pos = (pos + 0x100 + s + 0x3F) & ~0x3Fu;
    }
    return FALSE;
}

/* ---- badges ---- */

/* A badge's pixel art by role instead of color, because every texture has its own palette.
 * The palette index of each role is read from a reference pixel of the original badge. */
typedef struct {
    int x, y, w, h;
    const char *from; /* the original letter, which the texture must match */
    const char *to;
    const char *roles;
    u8 ref[6][2];     /* one reference pixel per role, in the order of `roles` */
} Badge;

/* X becomes Y on the dark round badge of CAMP and the field's skip. L letter, S its shadow,
 * O its light edge, B the badge. */
static const Badge kBadgeXtoY = {
    4, 3, 7, 8,
    "LLSOLLS"
    "LLSOLLS"
    "OLLLLSS"
    "BOLLSSB"
    "OLLLLOB"
    "LLSSLLS"
    "LLSBLLS"
    "SSSBSSS",
    "LLSOLLS"
    "LLSOLLS"
    "OLLLLSS"
    "BOLLSSB"
    "BOLLSBB"
    "BOLLSBB"
    "BOLLSBB"
    "BBSSSBB",
    "LSOB",
    {{4, 3}, {6, 3}, {7, 3}, {4, 6}},
};

/* Y becomes X on the ring of the field's action badge. L letter, S its shadow, H the
 * badge's light middle, D its darker edge. */
static const Badge kRingYtoX = {
    24, 24, 8, 7,
    "HLLSHLLS"
    "HLLSHLLS"
    "DSLLLLSS"
    "DDSLLSSD"
    "DDHLLSDD"
    "DDHLLSDD"
    "HDDSSSDH",
    "HLLSHLLS"
    "HSLLLLSS"
    "DDSLLSSD"
    "DDHLLSDD"
    "DHLLLLSD"
    "DLLSDLLS"
    "DDSSSDSS",
    "LSHD",
    {{25, 24}, {27, 24}, {28, 24}, {24, 26}},
};

static int texel(const u8 *t, int width, int x, int y)
{
    int i = y * width + x;
    return (t[i >> 1] >> ((i & 1) * 4)) & 15;
}

static void set_texel(u8 *t, int width, int x, int y, int v)
{
    int i = y * width + x, sh = (i & 1) * 4;
    t[i >> 1] = (u8)((t[i >> 1] & ~(15 << sh)) | (v << sh));
}

/* Redraws a badge in a 4-bit texture of the given width. dx and dy move it from the Badge's
 * position, for pictures that have the same letter elsewhere. */
static BOOL redraw(u8 *t, u32 size, int width, const Badge *b, int dx, int dy)
{
    int map[128], i, x, y, bx = b->x + dx, by = b->y + dy;
    if (bx < 0 || by < 0 || bx + b->w > width || (u32)((by + b->h) * width / 2) > size) return FALSE;
    for (i = 0; b->roles[i]; i++) map[(u8)b->roles[i]] = texel(t, width, b->ref[i][0] + dx, b->ref[i][1] + dy);
    for (y = 0; y < b->h; y++)
        for (x = 0; x < b->w; x++)
            if (texel(t, width, bx + x, by + y) != map[(u8)b->from[y * b->w + x]]) return FALSE;
    for (y = 0; y < b->h; y++)
        for (x = 0; x < b->w; x++) set_texel(t, width, bx + x, by + y, map[(u8)b->to[y * b->w + x]]);
    return TRUE;
}

/* camp_button7, 32 pixels wide, has A and B above X and Y, 12 pixels apart. The X and Y
 * badges trade places. */
static BOOL swap_xy_cells(u8 *t, u32 size)
{
    /* Pixels that tell the original X badge from the Y: x, y, X's palette index, Y's. */
    static const u8 kCheck[][4] = {{2, 12, 2, 1}, {3, 15, 1, 4}, {4, 17, 3, 1}, {3, 18, 3, 2},
                                   {8, 18, 3, 2}, {5, 19, 4, 3}, {6, 19, 2, 3}, {9, 20, 4, 2}};
    int x, y;
    size_t i;
    if (size < 32 * 22 / 2) return FALSE;
    for (i = 0; i < sizeof kCheck / sizeof kCheck[0]; i++)
        if (texel(t, 32, kCheck[i][0], kCheck[i][1]) != kCheck[i][2] ||
            texel(t, 32, kCheck[i][0] + 12, kCheck[i][1]) != kCheck[i][3])
            return FALSE;
    for (y = 11; y < 22; y++)
        for (x = 0; x < 12; x++) {
            int a = texel(t, 32, x, y), c = texel(t, 32, x + 12, y);
            set_texel(t, 32, x, y, c);
            set_texel(t, 32, x + 12, y, a);
        }
    return TRUE;
}

enum { BADGE_X_TO_Y, RING_Y_TO_X, CELLS_XY };

typedef struct {
    const char *path;   /* file in Data.bin */
    const char *member; /* member if that is a .pak, or NULL */
    int width, kind;
    int nth; /* which of the members with that name */
    int dx, dy; /* offset from the Badge's position */
} TexFix;

static const TexFix kTex[] = {
    {"Tex/Field/mc_camp_icon_01.ntft", NULL, 64, BADGE_X_TO_Y},
    {"Tex/Field/fld_pack.pak", "mc_camp_icon_01.ntft", 64, BADGE_X_TO_Y},
    {"Tex/Field/fld_pack.pak", "skip_1.ntft", 64, BADGE_X_TO_Y},
    {"Tex/Field/fld_pack.pak", "skip_1.ntft", 64, BADGE_X_TO_Y, 1}, /* pressed */
    {"Tex/MCBtl/btl_pack.pak", "skip_1.ntft", 64, BADGE_X_TO_Y},
    {"Tex/MCBtl/btl_pack.pak", "skip_1.ntft", 64, BADGE_X_TO_Y, 1},
    {"Tex/MCBtl/UI/skip_1.ntft", NULL, 64, BADGE_X_TO_Y},
    {"Tex/Field/sub_action1.ntft", NULL, 64, RING_Y_TO_X},
    {"Tex/Field/sub_action9.ntft", NULL, 64, RING_Y_TO_X},
    {"Tex/Field/fld_pack.pak", "sub_action1.ntft", 64, RING_Y_TO_X},
    {"Tex/Field/fld_pack.pak", "sub_action9.ntft", 64, RING_Y_TO_X},
    {"Tex/map/pack.pak", "sub_action1.ntft", 64, RING_Y_TO_X},
    /* the world map's Historia icon has the same Y, lower down */
    {"Tex/map/shistria.ntft", NULL, 64, RING_Y_TO_X, 0, 1, 13},
    {"Tex/map/pack.pak", "shistria.ntft", 64, RING_Y_TO_X, 0, -5, 9},
    {"Tex/Camp/cmp_pack.pak", "camp_button7.ntft", 32, CELLS_XY},
    {"Tex/Camp/tm_pack.pak", "camp_button7.ntft", 32, CELLS_XY},
    {"Tex/Camp_tmp/pack.pak", "camp_button7.ntft", 32, CELLS_XY},
    {"Tex/Camp_tmp/camp_button7.ntft", NULL, 32, CELLS_XY},
    {"Tex/Shop2/shop_pack.pak", "camp_button7.ntft", 32, CELLS_XY},
};

static int fix_texture(const TexFix *f)
{
    u32 off, size;
    u8 *orig, *t;
    BOOL ok = FALSE;
    if (!data_file(f->path, &off, &size)) return 0;
    if (f->member && !pak_member(off, size, f->member, f->nth, &off, &size)) return 0;
    if (size == 0 || size > 0x10000) return 0;
    orig = (u8 *)malloc(size);
    t = (u8 *)malloc(size);
    if (orig && t) {
        boot_rom_read(orig, off, size);
        memcpy(t, orig, size);
        switch (f->kind) {
        case BADGE_X_TO_Y: ok = redraw(t, size, f->width, &kBadgeXtoY, f->dx, f->dy); break;
        case RING_Y_TO_X: ok = redraw(t, size, f->width, &kRingYtoX, f->dx, f->dy); break;
        default: ok = swap_xy_cells(t, size); break;
        }
        if (ok) add_diff(off, orig, t, size);
    }
    free(orig);
    free(t);
    return ok;
}

/* ---- texts ---- */

/* Messages that mention the Y button. Text is stored with words separated by 0x00. */
static const char *const kMsg[] = {
    "Msg/ja/003/043/msg_016_010.msg",
    "Msg/ja/003/043/msg_016_011.msg",
    "Msg/ja/Event/evt001/514/003.msg",
    "Msg/ja/TimeMove/info/fee_exp.msg",
};

static int fix_message(const char *path)
{
    static const u8 kWord[] = {0, 'u', 't', 't', 'o', 'n'};
    u32 off, size, i;
    u8 *m;
    int n = 0;
    if (!data_file(path, &off, &size) || size > 0x10000) return 0;
    m = (u8 *)malloc(size);
    if (!m) return 0;
    boot_rom_read(m, off, size);
    for (i = 1; i + 8 <= size; i++) {
        if (m[i] == 'Y' && m[i - 1] == 0 && m[i + 1] == 0 && (m[i + 2] == 'B' || m[i + 2] == 'b') &&
            memcmp(m + i + 3, kWord + 1, 5) == 0) {
            add_byte(off + i, 'X');
            n++;
        }
    }
    free(m);
    return n;
}

/* Set from the settings on the PC, before the ROM is loaded. Always on in the Dreamcast
 * build. */
int rt_xbox_buttons = 1;

void xbox_buttons_build(void)
{
    u32 idxOff, idxSize, textures = 0, texts = 0;
    size_t i;
    g_count = 0;
    if (!rt_xbox_buttons) return;
    if (!nitro_find("Data", "Data.idx", &idxOff, &idxSize) || !nitro_find("Data", "Data.bin", &g_bin, &g_binSize) ||
        idxSize > 0x100000) {
        fprintf(stderr, "xbox buttons: Data.bin not found, the game's own labels stay\n");
        return;
    }
    g_idx = (u8 *)malloc(idxSize);
    if (!g_idx) return;
    boot_rom_read(g_idx, idxOff, idxSize);
    if (PortDataIndex_Init(&g_index, g_idx, idxSize)) {
        for (i = 0; i < sizeof kTex / sizeof kTex[0]; i++) textures += fix_texture(&kTex[i]);
        for (i = 0; i < sizeof kMsg / sizeof kMsg[0]; i++) texts += fix_message(kMsg[i]);
    }
    free(g_idx);
    g_idx = NULL;
    fprintf(stderr, "xbox buttons: %u of %u badges and %u texts relabelled\n", (unsigned)textures,
            (unsigned)(sizeof kTex / sizeof kTex[0]), (unsigned)texts);
}

void xbox_buttons_apply(u8 *dst, u32 off, u32 len)
{
    int i;
    for (i = 0; i < g_count; i++)
        if (g_bytes[i].off - off < len) dst[g_bytes[i].off - off] = g_bytes[i].val;
}

#endif /* PORT_XBOX_BUTTONS */
