#ifndef PORT_DC_DC_HUD_H
#define PORT_DC_DC_HUD_H

/* On-screen readout of what a frame costs (dc_hud.c, docs/dreamcast.md). */

/* After pvr_init. RH_HUD=1 shows it from the start, RH_HUD=2 with the CPUs timed apart. */
void DcHud_Init(void);
/* Cycles through off, on, and on with the CPUs timed separately (both triggers + B). */
void DcHud_Toggle(void);
/* Once a presented frame, before its scene begins. */
void DcHud_Frame(void);
/* Draws the readout in front of everything. Call inside the scene's opaque list. */
void DcHud_Draw(void);
/* Changes whenever what DcHud_Draw draws does. */
unsigned DcHud_Serial(void);

/* Draws 8x16 text as white on black RGB565 into buf, 16 rows of `width` pixels, cleared
 * first. */
void DcHud_Text(unsigned short *buf, int width, const char *str);

#endif
