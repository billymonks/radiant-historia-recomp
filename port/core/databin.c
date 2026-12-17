#include "port/databin.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port/bytes.h"
#include "port/log.h"
#include "port/path.h"

/*
 * Data.idx layout (more in tools/databin.py):
 *   u32 bucketCount, u32 0, then bucketCount * 6-byte buckets {u32 w0, u16 w1}
 *   w0 bit 0      : 1 = collision chain, 0 = single file
 *   w0 bits 1..25 : single -> file offset / 4 in Data.bin
 *                   chain  -> byte offset of the chain inside Data.idx
 *   size          = (w1 << 6) | (w0 >> 26)   (chain: size of entry 0)
 *   chain := u8 count, then per entry:
 *     u32 offset/4, [u32 size, only after the first], (u8 char, u8 pos)*, u8 0
 *   An entry matches when path[pos] == char for every pair.
 */

#define IDX_HEADER_SIZE 8
#define IDX_BUCKET_SIZE 6

static u32 NormalizeChar(u32 c) {
    if (c == '\\') c = '/';
    if (c >= 'A' && c <= 'Z') c += 'a' - 'A';
    return c;
}

u32 PortDataIndex_Hash(const char *path, u32 bucketCount) {
    const u8 *p = (const u8 *)path;
    u32 hash = NormalizeChar(*p++);
    if (hash == '/') {
        hash = 0; /* a leading slash does not change the hash */
    }
    while (*p != '\0') {
        hash = hash * 37u + NormalizeChar(*p++);
    }
    return hash & (bucketCount - 1);
}

BOOL PortDataIndex_Init(PortDataIndex *index, const u8 *idx, u32 idxSize) {
    u32 count;
    memset(index, 0, sizeof(*index));
    if (idx == NULL || idxSize < IDX_HEADER_SIZE) return FALSE;
    count = Port_ReadLE32(idx);
    if (count == 0 || (count & (count - 1)) != 0) return FALSE;
    if (IDX_HEADER_SIZE + (u64)count * IDX_BUCKET_SIZE > idxSize) return FALSE;
    index->idx = idx;
    index->idxSize = idxSize;
    index->bucketCount = count;
    return TRUE;
}

BOOL PortDataIndex_Lookup(const PortDataIndex *index, const char *path, u32 *offset, u32 *size) {
    const u8 *idx = index->idx;
    const u8 *bucket;
    size_t pathLen;
    u32 w0, w1, field, entrySize, count, pos, i;

    if (idx == NULL || path == NULL || path[0] == '\0') return FALSE;

    bucket = idx + IDX_HEADER_SIZE + PortDataIndex_Hash(path, index->bucketCount) * IDX_BUCKET_SIZE;
    w0 = Port_ReadLE32(bucket);
    w1 = Port_ReadLE16(bucket + 4);
    entrySize = (w1 << 6) + (w0 >> 26);
    field = (w0 << 6) >> 7; /* bits 1..25 */

    if (!(w0 & 1)) {
        *offset = field << 2;
        *size = entrySize;
        return TRUE;
    }

    /* Collision chain: pick the entry whose (char, position) checks all pass. */
    pathLen = strlen(path);
    if (field >= index->idxSize) return FALSE;
    count = idx[field];
    pos = field + 1;
    for (i = 0; i < count; i++) {
        u32 entry = pos;
        BOOL match = TRUE;

        pos += (i != 0) ? 8 : 4;
        for (;;) {
            u32 ch, at;
            if (pos >= index->idxSize) return FALSE;
            ch = idx[pos];
            if (ch == 0) break;
            if (pos + 1 >= index->idxSize) return FALSE;
            at = idx[pos + 1];
            if (at >= pathLen || NormalizeChar((u8)path[at]) != ch) {
                match = FALSE;
            }
            pos += 2;
        }
        pos += 1;

        if (match) {
            *offset = Port_ReadLE32(idx + entry) << 2;
            *size = (i != 0) ? Port_ReadLE32(idx + entry + 4) : entrySize;
            return TRUE;
        }
    }
    return FALSE;
}

/* ---- Archive on disk ---- */

static struct {
    BOOL open;
    u8 *idxData;
    PortDataIndex index;
    FILE *bin;
    u32 binSize;
} sArc;

static u8 *ReadWholeFile(const char *path, u32 *sizeOut) {
    FILE *f = fopen(path, "rb");
    long len;
    u8 *buf;
    if (f == NULL) return NULL;
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return NULL;
    }
    buf = (u8 *)malloc(len > 0 ? (size_t)len : 1);
    if (buf != NULL && len > 0 && fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    if (buf != NULL) *sizeOut = (u32)len;
    return buf;
}

BOOL PortDataBin_Open(const char *dataDir) {
    char path[PORT_PATH_MAX];
    long len;

    PortDataBin_Close();

    Port_JoinPath(path, sizeof(path), dataDir, "Data.idx");
    sArc.idxData = ReadWholeFile(path, &sArc.index.idxSize);
    if (sArc.idxData == NULL) {
        Port_Log("databin: cannot read %s\n", path);
        return FALSE;
    }
    if (!PortDataIndex_Init(&sArc.index, sArc.idxData, sArc.index.idxSize)) {
        Port_Log("databin: %s is not a valid index\n", path);
        PortDataBin_Close();
        return FALSE;
    }

    Port_JoinPath(path, sizeof(path), dataDir, "Data.bin");
    sArc.bin = fopen(path, "rb");
    if (sArc.bin == NULL) {
        Port_Log("databin: cannot open %s\n", path);
        PortDataBin_Close();
        return FALSE;
    }
    if (fseek(sArc.bin, 0, SEEK_END) != 0 || (len = ftell(sArc.bin)) < 0) {
        PortDataBin_Close();
        return FALSE;
    }
    sArc.binSize = (u32)len;
    sArc.open = TRUE;
    return TRUE;
}

void PortDataBin_Close(void) {
    if (sArc.bin != NULL) fclose(sArc.bin);
    free(sArc.idxData);
    memset(&sArc, 0, sizeof(sArc));
}

BOOL PortDataBin_IsOpen(void) {
    return sArc.open;
}

const PortDataIndex *PortDataBin_Index(void) {
    return &sArc.index;
}

u32 PortDataBin_Size(void) {
    return sArc.binSize;
}

BOOL PortDataBin_Lookup(const char *path, u32 *offset, u32 *size) {
    u32 o, s;
    if (!sArc.open || !PortDataIndex_Lookup(&sArc.index, path, &o, &s)) return FALSE;
    if ((u64)o + s > sArc.binSize) return FALSE;
    *offset = o;
    *size = s;
    return TRUE;
}

BOOL PortDataBin_Read(u32 offset, void *dst, u32 size) {
    if (!sArc.open || (u64)offset + size > sArc.binSize) return FALSE;
    if (fseek(sArc.bin, (long)offset, SEEK_SET) != 0) return FALSE;
    return fread(dst, 1, size, sArc.bin) == size;
}

void *PortDataBin_LoadFile(const char *path, u32 *sizeOut) {
    u32 offset, size;
    void *buf;
    if (!PortDataBin_Lookup(path, &offset, &size)) return NULL;
    buf = malloc(size > 0 ? size : 1);
    if (buf == NULL) return NULL;
    if (!PortDataBin_Read(offset, buf, size)) {
        free(buf);
        return NULL;
    }
    if (sizeOut != NULL) *sizeOut = size;
    return buf;
}
