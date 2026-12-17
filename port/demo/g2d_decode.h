#ifndef DEMO_G2D_DECODE_H
#define DEMO_G2D_DECODE_H

/* Minimal NCLR / NCGR / NSCR reader for the demo: draws one text-mode background. */

#include <types.h>

typedef struct DemoBg {
    u16 palette[256 * 16]; /* BGR555 */
    int bpp;               /* 4 or 8 */
    const u8 *chars;
    u32 charBytes;
    const u8 *map; /* u16 entries, row-major */
    int mapTilesW, mapTilesH;
} DemoBg;

/* Parses the three files (they stay owned by the caller). Returns FALSE on a format error. */
BOOL DemoBg_Parse(DemoBg *bg, const u8 *nclr, u32 nclrSize, const u8 *ncgr, u32 ncgrSize,
                  const u8 *nscr, u32 nscrSize);

/* Draws the background at a scroll offset into a 256x192 BGR555 framebuffer. */
void DemoBg_Draw(const DemoBg *bg, u16 *fb, int scrollX, int scrollY);

#endif /* DEMO_G2D_DECODE_H */
