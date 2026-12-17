#ifndef PORT_DC_DC_MENU_H
#define PORT_DC_DC_MENU_H

#include "port/platform.h"

/* Shows the boot menu (dc_menu.c) until A or START is pressed or its time is up. *lowres is
 * TRUE for 320x240 (240p), FALSE for 640x480. Returns FALSE if it could not be shown. */
BOOL DcMenu_Run(BOOL *lowres);
/* The first controller's buttons (CONT_*), or RH_MENU_KEYS's. Call once a frame. */
uint32_t DcMenu_Pad(void);

#endif
