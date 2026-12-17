#ifndef PORT_INTERNAL_H
#define PORT_INTERNAL_H

/* Hooks between the port runtime and the NitroSDK shims. Not for game code. */

#include <types.h>

/* nitro_os.c: runs the handler registered for OS_IE_V_BLANK if that IRQ is enabled. */
void NitroOs_DispatchVBlank(void);

/* nitro_fs.c: host folder that ROM paths resolve against. */
void NitroFs_SetRoot(const char *root);

#endif /* PORT_INTERNAL_H */
