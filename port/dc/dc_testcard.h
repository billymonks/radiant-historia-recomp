#ifndef PORT_DC_DC_TESTCARD_H
#define PORT_DC_DC_TESTCARD_H

#include "port/platform.h"

/* Sets up the video mode and the PowerVR for the game (dc_platform.c). */
BOOL DcVideo_Init(void);
/* Switches the game's picture from 640x480 to 320x240 (240p). Call it before the game
 * starts and after the boot menu and the test card, because it restarts the PowerVR and
 * their textures are lost. */
void DcVideo_Set240p(void);
BOOL DcVideo_Is240p(void);
/* Shows the PowerVR test card (dc_testcard.c) until START is pressed. */
void DcTestCard_Run(void);

#endif
