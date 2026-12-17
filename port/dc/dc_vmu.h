#ifndef PORT_DC_DC_VMU_H
#define PORT_DC_DC_VMU_H

/* The game's save and the port's settings on a memory card (dc_vmu.c). */

/* Called before the game starts. Reads the save and the settings from the memory cards and
 * writes them back from then on, with the icon of the cartridge image `rom`. The game's
 * backup chip must be made without a save file (backup.c's hooks). */
void DcVmu_Init(const char *rom);
/* Waits until the pending save and settings are written. Call before leaving the game. */
void DcVmu_Flush(void);

/* The stored setting for filtering the world's textures: 1 on, 0 off, -1 not stored. */
int DcVmu_WorldFilter(void);
/* Stores it; the writer thread writes it a moment later. */
void DcVmu_SetWorldFilter(int on);

#endif
