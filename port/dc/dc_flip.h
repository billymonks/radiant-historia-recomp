#ifndef PORT_DC_DC_FLIP_H
#define PORT_DC_DC_FLIP_H

/* When the PowerVR's pictures are shown (dc_flip.c). */

#include "port/platform.h"

/* Replaces KallistiOS's V-blank handler. Call after every pvr_init. */
void DcFlip_Init(void);
/* Call after pvr_scene_finish for a scene of the game. new3d: its 3D differs from the last
 * one's. */
void DcFlip_Sent(BOOL new3d);
/* Once a frame, for RH_FLIPLOG, with what became of its picture (pvr_gpu.c, gPvrOutcome). */
void DcFlip_Frame(char outcome);

extern u8 gDcFlipDelay; /* refreshes from a frame's start to its picture */
extern u32 gDcFlipLate; /* pictures that were not ready when due */

#endif
