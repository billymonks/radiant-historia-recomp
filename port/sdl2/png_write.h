/*
 * Writes and reads PNG files without a library, for screenshots and save states' pictures.
 */
#ifndef PORT_SDL2_PNG_WRITE_H
#define PORT_SDL2_PNG_WRITE_H

#include <types.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Writes a picture of w x h pixels, 3 bytes each (red first, or blue first with bgr), rows top down
 * and pitch bytes apart, to the PNG file `path`. Returns FALSE on failure. */
BOOL Png_Write(const char *path, const u8 *px, int pitch, int w, int h, BOOL bgr);

/* Reads the PNG file `path` as RGBA, 4 bytes a pixel, rows top down. Supports 8 bits a channel, RGB
 * or RGBA, not interlaced, which covers Png_Write and most programs. Returns NULL on failure. Free
 * the result with Png_Free. */
u8 *Png_Read(const char *path, int *w, int *h);
void Png_Free(u8 *rgba);

#ifdef __cplusplus
}
#endif

#endif /* PORT_SDL2_PNG_WRITE_H */
