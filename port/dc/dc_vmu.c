/*
 * The game's save (RADHIST.SAV) and the port's settings (RADHIST.CFG, 2 blocks) on a VMU.
 *
 * The save is the 64 KB backup chip, run-length coded: 6 blocks for a new game, 131 at worst. At
 * boot the newest save on any card is loaded. A thread writes it back once the game has stopped
 * touching the chip for a moment, because a card write takes seconds. A failed write is retried
 * every few seconds. It goes to the card it came from, or the first with room.
 */
#include <kos.h>
#include <dc/vmu_pkg.h>
#include <dc/vmufs.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port/platform.h"
#include "dc_vmu.h"

#define VMU_FILE "RADHIST.SAV"
#define VMU_MAGIC1 0x31534852u /* "RHS1": magic, image size, packed size */
#define VMU_MAGIC 0x32534852u  /* "RHS2": the same, then the file's count */
#define SAVE_MAX 0x20000u
#define CFG_FILE "RADHIST.CFG"
#define CFG_MAGIC 0x31434852u /* "RHC1" */
#define RETRY_SLEEPS 12       /* the writer's sleeps before it retries a save that no card took */

/* The settings file's data: the magic, then a byte for each setting. Later builds may add
 * bytes at the end; a missing one keeps its default. */
typedef struct DcSettings {
    u32 magic;
    u8 worldFilter;
    u8 pad[3];
} DcSettings;

/* port/hw/backup.c */
extern BOOL (*backup_load_hook)(u8 *mem, u32 size);
extern void (*backup_saved_hook)(const u8 *mem, u32 size);
extern volatile u32 backup_serial;

static mutex_t sLock = MUTEX_INITIALIZER;
static const u8 *volatile sMem;      /* the chip's image, where backup.c keeps it */
static volatile u32 sMemSize;
static volatile u32 sWritten, sTried; /* backup_serial of the image on the card, and of the last one tried */
static u32 sCount;                    /* count of the newest file on a card */
static int sPort = -1, sUnit;         /* the card in use */
static void *sBoot;                   /* the card's file, kept from boot until the chip is made */
static const u8 *sBootData;           /* its packed image */
static u32 sBootPacked, sBootSize;
static int sWorldFilter = -1;         /* 1 on, 0 off, -1 not set */
static u32 sCfgGen, sCfgWritten;
static volatile BOOL sFlush;          /* DcVmu_Flush: write pending data without waiting */

/* Run-length code. Control byte c: 0x00-0x7F, c + 1 literal bytes follow; 0x80-0xFF, the next
 * byte is repeated c - 0x80 + 3 times. Returns the packed size, or 0 if it would exceed `cap`.
 * Only measures if `out` is NULL. */
static u32 rle_pack(const u8 *in, u32 n, u8 *out, u32 cap)
{
    u32 i = 0, o = 0, lit = 0, litLen = 0; /* open literal block: its control byte is at
                                            * lit, with litLen bytes */
    while (i < n) {
        u8 b = in[i];
        u32 run = 1;
        while (i + run < n && in[i + run] == b && run < 130) run++;
        if (run >= 3) {
            if (out) {
                if (o + 2 > cap) return 0;
                out[o] = (u8)(0x80 + run - 3);
                out[o + 1] = b;
            }
            o += 2;
            i += run;
            litLen = 0;
        } else {
            if (litLen == 0 || litLen == 128) {
                if (out) {
                    if (o + 1 > cap) return 0;
                    out[o] = 0;
                }
                lit = o++;
                litLen = 0;
            } else if (out) {
                out[lit]++;
            }
            if (out) {
                if (o + 1 > cap) return 0;
                out[o] = b;
            }
            o++;
            i++;
            litLen++;
        }
    }
    return o;
}

/* If `out` is NULL, only checks that the data unpacks to `size` bytes. */
static BOOL rle_unpack(const u8 *in, u32 n, u8 *out, u32 size)
{
    u32 i = 0, o = 0;
    while (i < n) {
        u32 c = in[i++], k;
        if (c < 0x80) {
            k = c + 1;
            if (i + k > n || o + k > size) return FALSE;
            if (out) memcpy(out + o, in + i, k);
            i += k;
        } else {
            k = c - 0x80 + 3;
            if (i >= n || o + k > size) return FALSE;
            if (out) memset(out + o, in[i], k);
            i++;
        }
        o += k;
    }
    return o == size;
}

static maple_device_t *card_at(int port, int unit)
{
    maple_device_t *dev = maple_enum_dev(port, unit);
    return dev && dev->valid && (dev->info.functions & MAPLE_FUNC_MEMCARD) ? dev : NULL;
}

/* The DS banner's icon, converted (load_banner). */
static BOOL sHaveBanner;
static u16 sBannerPal[16];
static u8 sBannerIcon[512];

/* The ROM header has the banner's offset at 0x68. The banner's icon is 32x32 at +0x20 (8x8
 * tiles, 4 bpp, left pixel in the low nibble) with 16 BGR555 colors at +0x220, color 0
 * transparent. A VMU icon is stored in rows, left pixel in the high nibble, with ARGB4444
 * colors. */
static void load_banner(const char *rom)
{
    FILE *f = rom ? fopen(rom, "rb") : NULL;
    u8 b[0x240], h[4];
    u32 off;
    int x, y, i;
    if (!f) return;
    if (fseek(f, 0x68, SEEK_SET) == 0 && fread(h, 1, 4, f) == 4 &&
        (off = (u32)h[0] | (u32)h[1] << 8 | (u32)h[2] << 16 | (u32)h[3] << 24) != 0 &&
        fseek(f, (long)off, SEEK_SET) == 0 && fread(b, 1, sizeof b, f) == sizeof b) {
        memset(sBannerIcon, 0, sizeof sBannerIcon);
        for (y = 0; y < 32; y++) {
            for (x = 0; x < 32; x++) {
                u8 v = b[0x20 + ((y >> 3) * 4 + (x >> 3)) * 32 + (y & 7) * 4 + ((x & 7) >> 1)];
                u8 c = x & 1 ? v >> 4 : v & 15;
                sBannerIcon[y * 16 + x / 2] |= (u8)(x & 1 ? c : c << 4);
            }
        }
        for (i = 0; i < 16; i++) {
            u32 c = (u32)b[0x220 + i * 2] | (u32)b[0x221 + i * 2] << 8;
            sBannerPal[i] = (u16)((i ? 0xF000 : 0) | ((c & 31) >> 1) << 8 | (((c >> 5) & 31) >> 1) << 4 |
                                  ((c >> 10) & 31) >> 1);
        }
        sHaveBanner = TRUE;
    }
    fclose(f);
    printf("[rhdc] memory card icon: %s\n", sHaveBanner ? "the cartridge's banner" : "none in the cartridge, an hourglass");
}

/* The files' icon: the cartridge's banner, or a drawn hourglass if it could not be read. */
static void make_icon(vmu_pkg_t *pkg, u8 *icon)
{
    int x, y;
    memset(pkg->icon_pal, 0, sizeof pkg->icon_pal);
    pkg->icon_cnt = 1;
    pkg->icon_anim_speed = 0;
    pkg->icon_data = icon;
    if (sHaveBanner) {
        memcpy(pkg->icon_pal, sBannerPal, sizeof sBannerPal);
        memcpy(icon, sBannerIcon, sizeof sBannerIcon);
        return;
    }
    pkg->icon_pal[0] = 0xF213; /* ground */
    pkg->icon_pal[1] = 0xFEC6; /* gold */
    pkg->icon_pal[2] = 0xFFFF;
    memset(icon, 0, 512);
    for (y = 0; y < 32; y++) {
        for (x = 0; x < 32; x++) {
            int d = y < 16 ? y : 31 - y, half = 13 - (d * 12) / 15, c = 0;
            if (y >= 3 && y <= 28) {
                if (y <= 4 || y >= 27) c = x >= 4 && x <= 27 ? 1 : 0;
                else if (x >= 16 - half - 1 && x <= 15 + half + 1) c = (x < 16 - half || x > 15 + half) ? 1 : (y > 16 ? 2 : 0);
            }
            if (c) icon[y * 16 + x / 2] |= (u8)(x & 1 ? c : c << 4);
        }
    }
}

/* The title for the VMU's 48x32 screen, as it is seen while in the pad. '#' is dark. */
static const char kLcdArt[32][49] = {
    "................................................",
    "................................................",
    "................................................",
    "................................................",
    "...####...###..####...###...###..#...#.#####....",
    "...#...#.#...#.#...#...#...#...#.##..#...#......",
    "...#...#.#...#.#...#...#...#...#.##..#...#......",
    "...####..#####.#...#...#...#####.#.#.#...#......",
    "...#.#...#...#.#...#...#...#...#.#..##...#......",
    "...#..#..#...#.#...#...#...#...#.#..##...#......",
    "...#...#.#...#.####...###..#...#.#...#...#......",
    "................................................",
    "................................................",
    ".......................##.......................",
    "......................#..#......................",
    "...#.#################....#################.#...",
    "......................#..#......................",
    ".......................##.......................",
    "................................................",
    "................................................",
    "#...#..###...####.#####..###..####...###...###..",
    "#...#...#...#.......#...#...#.#...#...#...#...#.",
    "#...#...#...#.......#...#...#.#...#...#...#...#.",
    "#####...#....###....#...#...#.####....#...#####.",
    "#...#...#.......#...#...#...#.#.#.....#...#...#.",
    "#...#...#.......#...#...#...#.#..#....#...#...#.",
    "#...#..###..####....#....###..#...#..###..#...#.",
    "................................................",
    "................................................",
    "................................................",
    "................................................",
    "................................................",
};

/* Draws the title on each VMU screen that does not show it yet, including ones plugged in
 * later. vmu_draw_lcd_xbm takes '.' for a dark pixel. */
static void lcd_update(void)
{
    static char xbm[48 * 32];
    static u8 shown; /* bit (port * 2 + unit - 1): this VMU shows the title */
    int p, u, i;
    if (!xbm[0])
        for (i = 0; i < 48 * 32; i++) xbm[i] = kLcdArt[i / 48][i % 48] == '#' ? '.' : '+';
    for (p = 0; p < 4; p++) {
        for (u = 1; u <= 2; u++) {
            maple_device_t *dev = maple_enum_dev(p, u);
            u8 bit = (u8)(1 << (p * 2 + u - 1));
            if (!dev || !dev->valid || !(dev->info.functions & MAPLE_FUNC_LCD)) {
                shown &= (u8)~bit;
            } else if (!(shown & bit) && vmu_draw_lcd_xbm(dev, xbm) == MAPLE_EOK) {
                shown |= bit;
            }
        }
    }
}

/* A VMU file's CRC, computed with its own CRC field zero. */
static u16 pkg_crc(const u8 *buf, u32 size)
{
    u32 i, c;
    u16 n = 0;
    for (i = 0; i < size; i++) {
        n ^= (u16)(buf[i] << 8);
        for (c = 0; c < 8; c++) n = (u16)(n & 0x8000 ? (n << 1) ^ 0x1021 : n << 1);
    }
    return n;
}

/* Builds a VMU file with at least `len` zeroed data bytes at *data, which the caller fills
 * before pkg_seal. The file is padded to whole blocks, because vmufs_write reads whole
 * blocks. */
static u8 *pkg_new(const char *desc, u32 len, u32 *size, u8 **data)
{
    static u8 icon[512];
    const u32 head = sizeof(vmu_hdr_t) + 512;
    vmu_pkg_t pkg;
    u8 *out = NULL;
    int outSize = 0;
    memset(&pkg, 0, sizeof pkg);
    strcpy(pkg.desc_short, "Radiant Historia");
    strcpy(pkg.desc_long, desc);
    strcpy(pkg.app_id, "RADIANT HISTORIA");
    make_icon(&pkg, icon);
    pkg.eyecatch_type = VMUPKG_EC_NONE;
    pkg.data_len = (int)(((head + len + 511) & ~511u) - head);
    pkg.data = NULL;
    if (vmu_pkg_build(&pkg, &out, &outSize) < 0 || !out) return NULL;
    *size = (u32)outSize;
    *data = out + head;
    return out;
}

static void pkg_seal(u8 *out, u32 size)
{
    vmu_hdr_t *hdr = (vmu_hdr_t *)out;
    hdr->crc = 0;
    hdr->crc = pkg_crc(out, size);
}

/* Writes the file to a card, replacing an older one. vmufs_write counts the old file's
 * blocks as free and writes nothing if there is not enough room. */
static BOOL card_put(maple_device_t *dev, const char *name, u8 *out, u32 size)
{
    int rc = vmufs_write(dev, name, out, (int)size, VMUFS_OVERWRITE);
    printf("[rhdc] %s: %u bytes to the card in %c%d: %s\n", name, (unsigned)size, 'A' + dev->port, dev->unit,
           rc < 0 ? "failed" : "written");
    return rc >= 0;
}

/* Writes the file to the save's card, or else to the first card that takes it. With
 * `follow`, that one becomes the save's card. */
static BOOL cards_put(const char *name, u8 *out, u32 size, BOOL follow)
{
    maple_device_t *dev = sPort >= 0 ? card_at(sPort, sUnit) : NULL;
    int p, u;
    if (dev && card_put(dev, name, out, size)) return TRUE;
    for (p = 0; p < 4; p++) {
        for (u = 1; u <= 2; u++) {
            dev = card_at(p, u);
            if (dev && !(p == sPort && u == sUnit) && card_put(dev, name, out, size)) {
                if (follow) {
                    sPort = p;
                    sUnit = u;
                }
                return TRUE;
            }
        }
    }
    return FALSE;
}

/* Writes the chip's image as it stood at backup_serial `gen`. Returns 1 if written, 0 if no
 * card took it or memory ran out, -1 if the image has changed meanwhile and nothing was
 * written. */
static int write_save(u32 gen)
{
    const u8 *mem = sMem;
    u32 size = sMemSize, packed, outSize, head[4];
    u8 *out, *data;
    BOOL ok;
    packed = rle_pack(mem, size, NULL, 0);
    out = pkg_new("Radiant Historia save data", sizeof head + packed, &outSize, &data);
    if (!out) {
        printf("[rhdc] save: no memory for a file of %u bytes\n", (unsigned)(sizeof head + packed));
        return 0;
    }
    if (rle_pack(mem, size, data + sizeof head, packed) != packed || backup_serial != gen) {
        free(out);
        return -1;
    }
    head[0] = VMU_MAGIC;
    head[1] = size;
    head[2] = packed;
    head[3] = sCount + 1;
    memcpy(data, head, sizeof head);
    pkg_seal(out, outSize);
    ok = cards_put(VMU_FILE, out, outSize, TRUE);
    free(out);
    if (ok) sCount++;
    else printf("[rhdc] save: no memory card took it\n");
    return ok;
}

static BOOL write_settings(const DcSettings *cfg)
{
    u32 outSize;
    u8 *data, *out = pkg_new("Radiant Historia settings", sizeof *cfg, &outSize, &data);
    BOOL ok;
    if (!out) return FALSE;
    memcpy(data, cfg, sizeof *cfg);
    pkg_seal(out, outSize);
    ok = cards_put(CFG_FILE, out, outSize, FALSE);
    free(out);
    if (!ok) printf("[rhdc] settings: no memory card took them\n");
    return ok;
}

/* Reads the settings from the first card that has them. */
static void read_settings(void)
{
    int p, u;
    for (p = 0; p < 4; p++) {
        for (u = 1; u <= 2; u++) {
            maple_device_t *dev = card_at(p, u);
            void *buf = NULL;
            int n = 0;
            vmu_pkg_t pkg;
            DcSettings cfg;
            if (!dev || vmufs_read(dev, CFG_FILE, &buf, &n) < 0 || !buf) continue;
            memset(&cfg, 0, sizeof cfg);
            if (vmu_pkg_parse((uint8_t *)buf, (size_t)n, &pkg) >= 0 && pkg.data_len >= 4) {
                memcpy(&cfg, pkg.data, (size_t)pkg.data_len < sizeof cfg ? (size_t)pkg.data_len : sizeof cfg);
                if (cfg.magic == CFG_MAGIC && pkg.data_len >= 5) {
                    sWorldFilter = cfg.worldFilter != 0;
                    printf("[rhdc] settings: read from the card in %c%d (world filtering %s)\n", 'A' + p, u,
                           sWorldFilter ? "on" : "off");
                    free(buf);
                    return;
                }
            }
            free(buf);
        }
    }
}

int DcVmu_WorldFilter(void) { return sWorldFilter; }

void DcVmu_SetWorldFilter(int on)
{
    mutex_lock(&sLock);
    sWorldFilter = on != 0;
    sCfgGen++;
    mutex_unlock(&sLock);
}

static void *writer(void *arg)
{
    u32 seen = 0, cfgSeen = 0;
    int hold = 0; /* sleeps left before a save that no card took is retried */
    (void)arg;
    for (;;) {
        u32 gen, cfgGen;
        BOOL cfgDue;
        DcSettings cfg;
        thd_sleep(sFlush ? 50 : 400);
        lcd_update();
        mutex_lock(&sLock);
        /* settings are written once they have been unchanged for one sleep */
        cfgGen = sCfgGen;
        cfgDue = cfgGen != sCfgWritten && (cfgGen == cfgSeen || sFlush);
        cfgSeen = cfgGen;
        memset(&cfg, 0, sizeof cfg);
        cfg.magic = CFG_MAGIC;
        cfg.worldFilter = (u8)(sWorldFilter > 0);
        mutex_unlock(&sLock);
        /* Marked as written even if no card took them. The next change tries again. */
        if (cfgDue) {
            write_settings(&cfg);
            sCfgWritten = cfgGen;
        }
        /* The save is written once the image has been unchanged for one sleep. One that no
         * card took is retried after RETRY_SLEEPS, or at once when it has changed. */
        gen = backup_serial;
        if (sMem && gen != sWritten && (gen == seen || sFlush) && (gen != sTried || hold-- <= 0)) {
            int r = write_save(gen);
            if (r >= 0) {
                sTried = gen;
                if (r) sWritten = gen;
                else hold = RETRY_SLEEPS;
            }
        }
        seen = gen;
    }
    return NULL;
}

/* backup.c has made the chip: unpacks the card's save into its image. */
static BOOL load(u8 *mem, u32 size)
{
    BOOL ok = sBoot && sBootSize == size && rle_unpack(sBootData, sBootPacked, mem, size);
    if (sBoot && !ok) printf("[rhdc] save: the card's file is not this chip's image (%u bytes)\n", (unsigned)sBootSize);
    free(sBoot);
    sBoot = NULL;
    sMemSize = size;
    sMem = mem;
    return ok;
}

/* Called by backup_flush after the image has changed. The writer notices through
 * backup_serial. */
static void saved(const u8 *mem, u32 size)
{
    sMemSize = size;
    sMem = mem;
}

/* Waits until the pending save and settings are written or no card took them, at most 15
 * seconds. A full save takes a few. */
void DcVmu_Flush(void)
{
    int i;
    sFlush = TRUE;
    for (i = 0; i < 300; i++) {
        u32 gen = backup_serial;
        BOOL busy;
        mutex_lock(&sLock);
        busy = (sMem && gen != sTried && gen != sWritten) || sCfgGen != sCfgWritten;
        mutex_unlock(&sLock);
        if (!busy) break;
        thd_sleep(50);
    }
}

/* Finds the packed image in a card's file. Returns FALSE if it is not a save of this port. */
static BOOL parse_save(void *buf, int n, const u8 **data, u32 *packed, u32 *size, u32 *count)
{
    vmu_pkg_t pkg;
    u32 head[4] = {0, 0, 0, 0}, len;
    if (vmu_pkg_parse((uint8_t *)buf, (size_t)n, &pkg) < 0 || pkg.data_len < 12) return FALSE;
    memcpy(head, pkg.data, 12);
    if (head[0] == VMU_MAGIC && pkg.data_len >= 16) {
        memcpy(head, pkg.data, 16);
        len = 16;
    } else if (head[0] == VMU_MAGIC1) {
        len = 12;
    } else {
        return FALSE;
    }
    if (head[1] > SAVE_MAX || head[2] > (u32)pkg.data_len - len) return FALSE;
    if (!rle_unpack(pkg.data + len, head[2], NULL, head[1])) return FALSE;
    *data = pkg.data + len;
    *size = head[1];
    *packed = head[2];
    *count = head[3];
    return TRUE;
}

/* Called before the game starts. Keeps the newest save for the chip, reads the settings and
 * the icon from the cartridge image `rom`, and starts the writer thread. */
void DcVmu_Init(const char *rom)
{
    int p, u;
    load_banner(rom);
    lcd_update();
    for (p = 0; p < 4; p++) {
        for (u = 1; u <= 2; u++) {
            maple_device_t *dev = card_at(p, u);
            void *buf = NULL;
            const u8 *data;
            u32 packed, size, count;
            int n = 0;
            if (!dev || vmufs_read(dev, VMU_FILE, &buf, &n) < 0 || !buf) continue;
            if (!parse_save(buf, n, &data, &packed, &size, &count)) {
                printf("[rhdc] save: the file on the card in %c%d is not a save of this build\n", 'A' + p, u);
            } else if (!sBoot || count > sCount) {
                free(sBoot);
                sBoot = buf;
                sBootData = data;
                sBootPacked = packed;
                sBootSize = size;
                sCount = count;
                sPort = p;
                sUnit = u;
                buf = NULL;
                printf("[rhdc] save: on the card in %c%d (%d bytes, count %u)\n", 'A' + p, u, n, (unsigned)count);
            }
            free(buf);
        }
    }
    if (sPort < 0) printf("[rhdc] save: none on a memory card\n");
    else printf("[rhdc] save: read from the card in %c%d\n", 'A' + sPort, sUnit);
    read_settings();
    backup_load_hook = load;
    backup_saved_hook = saved;
    thd_create(true, writer, NULL);
}
