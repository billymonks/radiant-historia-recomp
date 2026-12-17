#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "port/log.h"
#include "port/path.h"

void Port_Log(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fflush(stderr);
}

void Port_JoinPath(char *dst, size_t dstSize, const char *dir, const char *name) {
    size_t n;
    if (dstSize == 0) return;
    while (*name == '/' || *name == '\\') name++;
    if (dir == NULL || dir[0] == '\0') {
        snprintf(dst, dstSize, "%s", name);
        return;
    }
    n = strlen(dir);
    if (dir[n - 1] == '/' || dir[n - 1] == '\\') {
        snprintf(dst, dstSize, "%s%s", dir, name);
    } else {
        snprintf(dst, dstSize, "%s/%s", dir, name);
    }
}

BOOL Port_FileExists(const char *path) {
    FILE *f = fopen(path, "rb");
    if (f == NULL) return FALSE;
    fclose(f);
    return TRUE;
}
