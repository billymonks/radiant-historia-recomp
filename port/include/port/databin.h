#ifndef PORT_DATABIN_H
#define PORT_DATABIN_H

#include <stddef.h>
#include <types.h>

/* Reads files from the game's Data/Data.bin, with the same index and lookup as the game
 * (0x0210A080 / 0x0210A0F4; format in tools/databin.py). */

/* Index-only part, usable without any file I/O (the test feeds it a buffer). */
typedef struct PortDataIndex {
    const u8 *idx;   /* whole Data.idx */
    u32 idxSize;
    u32 bucketCount; /* power of two (2048 in the USA release) */
} PortDataIndex;

/* Returns TRUE if idx looks valid. Does not copy the buffer. */
BOOL PortDataIndex_Init(PortDataIndex *index, const u8 *idx, u32 idxSize);

/* Same hash as 0x0210A080: case-insensitive, '\\' == '/', leading '/' ignored. */
u32 PortDataIndex_Hash(const char *path, u32 bucketCount);

/* Returns TRUE and fills *offset/*size (byte offset/size in Data.bin) if path is present. */
BOOL PortDataIndex_Lookup(const PortDataIndex *index, const char *path, u32 *offset, u32 *size);

/* ---- Archive on disk ---- */

/* Opens Data.idx and Data.bin in dataDir, the ROM's "Data" folder. FALSE (and logs why) on
 * failure. */
BOOL PortDataBin_Open(const char *dataDir);
void PortDataBin_Close(void);
BOOL PortDataBin_IsOpen(void);
const PortDataIndex *PortDataBin_Index(void);
u32 PortDataBin_Size(void);

BOOL PortDataBin_Lookup(const char *path, u32 *offset, u32 *size);

/* Reads size bytes at offset of Data.bin into dst. */
BOOL PortDataBin_Read(u32 offset, void *dst, u32 size);

/* Loads a whole archived file into a malloc'd buffer (free with free()). NULL if missing. */
void *PortDataBin_LoadFile(const char *path, u32 *sizeOut);

#endif /* PORT_DATABIN_H */
