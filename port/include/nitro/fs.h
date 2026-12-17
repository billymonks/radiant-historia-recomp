#ifndef NITRO_FS_H
#define NITRO_FS_H

/*
 * NitroSDK FS_ subset. ROM paths ("Data/Data.bin") are read from the data folder
 * (docs/port_internals.md).
 *
 * FSFile is a host struct here, not the SDK's 0x48 bytes.
 */

#include <types.h>

#define FS_DMA_NOT_USE ((u32)~0)

typedef enum FSSeekFileMode {
    FS_SEEK_SET = 0,
    FS_SEEK_CUR = 1,
    FS_SEEK_END = 2
} FSSeekFileMode;

typedef struct FSFile {
    void *host; /* host file handle */
    u32 length;
    u32 position;
} FSFile;

void FS_Init(u32 default_dma_no);
BOOL FS_IsAvailable(void);

void FS_InitFile(FSFile *file);
BOOL FS_OpenFile(FSFile *file, const char *path);
BOOL FS_CloseFile(FSFile *file);
BOOL FS_IsFile(const FSFile *file);

/* Returns bytes read, or -1 on error. */
s32 FS_ReadFile(FSFile *file, void *dst, s32 len);
BOOL FS_SeekFile(FSFile *file, s32 offset, FSSeekFileMode origin);
BOOL FS_SeekFileToBegin(FSFile *file);

u32 FS_GetLength(const FSFile *file);
u32 FS_GetPosition(const FSFile *file);

#endif /* NITRO_FS_H */
