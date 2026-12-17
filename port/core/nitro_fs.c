#include "nitro/fs.h"

#include <stdio.h>
#include <string.h>

#include "port/log.h"
#include "port/path.h"
#include "port_internal.h"

static char sRoot[PORT_PATH_MAX];
static BOOL sAvailable;

void NitroFs_SetRoot(const char *root) {
    snprintf(sRoot, sizeof(sRoot), "%s", root != NULL ? root : "");
}

void FS_Init(u32 default_dma_no) {
    (void)default_dma_no;
    sAvailable = TRUE;
}

BOOL FS_IsAvailable(void) {
    return sAvailable;
}

void FS_InitFile(FSFile *file) {
    memset(file, 0, sizeof(*file));
}

BOOL FS_OpenFile(FSFile *file, const char *path) {
    char host[PORT_PATH_MAX];
    FILE *f;
    long len;

    FS_InitFile(file);
    Port_JoinPath(host, sizeof(host), sRoot, path);
    f = fopen(host, "rb");
    if (f == NULL) {
        Port_Log("FS_OpenFile: %s not found (%s)\n", path, host);
        return FALSE;
    }
    if (fseek(f, 0, SEEK_END) != 0 || (len = ftell(f)) < 0 || fseek(f, 0, SEEK_SET) != 0) {
        fclose(f);
        return FALSE;
    }
    file->host = f;
    file->length = (u32)len;
    file->position = 0;
    return TRUE;
}

BOOL FS_CloseFile(FSFile *file) {
    if (file->host == NULL) return FALSE;
    fclose((FILE *)file->host);
    FS_InitFile(file);
    return TRUE;
}

BOOL FS_IsFile(const FSFile *file) {
    return file->host != NULL;
}

s32 FS_ReadFile(FSFile *file, void *dst, s32 len) {
    size_t got;
    if (file->host == NULL || len < 0) return -1;
    if ((u32)len > file->length - file->position) len = (s32)(file->length - file->position);
    if (fseek((FILE *)file->host, (long)file->position, SEEK_SET) != 0) return -1;
    got = fread(dst, 1, (size_t)len, (FILE *)file->host);
    file->position += (u32)got;
    return (s32)got;
}

BOOL FS_SeekFile(FSFile *file, s32 offset, FSSeekFileMode origin) {
    long long pos;
    if (file->host == NULL) return FALSE;
    switch (origin) {
    case FS_SEEK_SET: pos = offset; break;
    case FS_SEEK_CUR: pos = (long long)file->position + offset; break;
    case FS_SEEK_END: pos = (long long)file->length + offset; break;
    default: return FALSE;
    }
    /* The SDK clamps to the file bounds. */
    if (pos < 0) pos = 0;
    if (pos > (long long)file->length) pos = file->length;
    file->position = (u32)pos;
    return TRUE;
}

BOOL FS_SeekFileToBegin(FSFile *file) {
    return FS_SeekFile(file, 0, FS_SEEK_SET);
}

u32 FS_GetLength(const FSFile *file) {
    return file->length;
}

u32 FS_GetPosition(const FSFile *file) {
    return file->position;
}
