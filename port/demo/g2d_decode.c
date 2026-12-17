#include "g2d_decode.h"

#include <string.h>

#include "port/bytes.h"
#include "port/compositor.h"

/*
 * NITRO files: header {magic[4], u16 bom, u16 version, u32 size, u16 headerSize, u16 sections},
 * then sections {magic[4], u32 size, ...}. Section magics are stored byte-reversed
 * ("TTLP" = PLTT).
 */
static const u8 *FindSection(const u8 *file, u32 size, const char *magic, u32 *secSize) {
    u32 pos, n, i;
    if (size < 16) return NULL;
    pos = Port_ReadLE16(file + 12);
    n = Port_ReadLE16(file + 14);
    for (i = 0; i < n && pos + 8 <= size; i++) {
        u32 s = Port_ReadLE32(file + pos + 4);
        if (memcmp(file + pos, magic, 4) == 0) {
            if (s > size - pos) s = size - pos;
            *secSize = s;
            return file + pos;
        }
        if (s < 8) break;
        pos += s;
    }
    return NULL;
}

BOOL DemoBg_Parse(DemoBg *bg, const u8 *nclr, u32 nclrSize, const u8 *ncgr, u32 ncgrSize,
                  const u8 *nscr, u32 nscrSize) {
    const u8 *s;
    u32 secSize, dataOff, dataSize, n, i;

    memset(bg, 0, sizeof(*bg));

    /* PLTT: u32 depth (3 = 4bpp, 4 = 8bpp), u32 ext, u32 dataSize, u32 dataOffset (from +8). */
    s = FindSection(nclr, nclrSize, "TTLP", &secSize);
    if (s == NULL || secSize < 0x18) return FALSE;
    dataOff = 8 + Port_ReadLE32(s + 0x14);
    if (dataOff >= secSize) return FALSE;
    n = (secSize - dataOff) / 2; /* the dataSize field is unreliable; use the section size */
    if (n > 256 * 16) n = 256 * 16;
    for (i = 0; i < n; i++) bg->palette[i] = Port_ReadLE16(s + dataOff + i * 2);

    /* CHAR: u16 tilesH, u16 tilesW, u32 depth, u32 mapping, u32 type, u32 dataSize, u32 dataOffset. */
    s = FindSection(ncgr, ncgrSize, "RAHC", &secSize);
    if (s == NULL || secSize < 0x20) return FALSE;
    bg->bpp = Port_ReadLE32(s + 0x0C) == 4 ? 8 : 4;
    dataSize = Port_ReadLE32(s + 0x18);
    dataOff = 8 + Port_ReadLE32(s + 0x1C);
    if (dataOff > secSize || dataSize > secSize - dataOff) return FALSE;
    bg->chars = s + dataOff;
    bg->charBytes = dataSize;

    /* SCRN: u16 widthPx, u16 heightPx, u16 colorMode, u16 format, u32 dataSize, then entries. */
    s = FindSection(nscr, nscrSize, "NRCS", &secSize);
    if (s == NULL || secSize < 0x14) return FALSE;
    bg->mapTilesW = Port_ReadLE16(s + 0x08) / 8;
    bg->mapTilesH = Port_ReadLE16(s + 0x0A) / 8;
    dataSize = Port_ReadLE32(s + 0x10);
    if (dataSize > secSize - 0x14 || (u32)(bg->mapTilesW * bg->mapTilesH * 2) > dataSize) return FALSE;
    bg->map = s + 0x14;
    return bg->mapTilesW > 0 && bg->mapTilesH > 0;
}

void DemoBg_Draw(const DemoBg *bg, u16 *fb, int scrollX, int scrollY) {
    int x, y;
    int mapW = bg->mapTilesW * 8, mapH = bg->mapTilesH * 8;
    u32 tileBytes = bg->bpp == 8 ? 64 : 32;

    for (y = 0; y < PORT_SCREEN_H; y++) {
        int my = ((y + scrollY) % mapH + mapH) % mapH;
        for (x = 0; x < PORT_SCREEN_W; x++) {
            int mx = ((x + scrollX) % mapW + mapW) % mapW;
            u32 e = Port_ReadLE16(bg->map + ((my / 8) * bg->mapTilesW + mx / 8) * 2);
            u32 tile = e & 0x3FF, pal = e >> 12;
            int px = mx & 7, py = my & 7;
            u32 at, idx;
            if (e & 0x400) px = 7 - px;
            if (e & 0x800) py = 7 - py;
            if (bg->bpp == 8) {
                at = tile * tileBytes + py * 8 + px;
                idx = at < bg->charBytes ? bg->chars[at] : 0;
            } else {
                at = tile * tileBytes + py * 4 + px / 2;
                idx = at < bg->charBytes ? (bg->chars[at] >> ((px & 1) * 4)) & 0xF : 0;
                idx += pal * 16;
            }
            /* Index 0 is transparent: show the backdrop (palette entry 0). */
            fb[y * PORT_SCREEN_W + x] = bg->palette[(idx & 0xF) == 0 && bg->bpp == 4 ? 0 : idx] & 0x7FFF;
        }
    }
}
