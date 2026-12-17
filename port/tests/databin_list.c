/*
 * databin_list <Data dir>
 *
 * Looks up every name in Data.ndx with the port's Data.bin reader, for check_databin.py. One line a
 * name:
 *
 *   resolved:    "%08x %8d  <name>"   (as `tools/databin.py list`)
 *   unresolved:  "UNRESOLVED <name>"
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port/bytes.h"
#include "port/databin.h"
#include "port/path.h"

static u8 *sNdx;
static u32 sNdxSize;
static u32 sResolved, sUnresolved;

static u8 *ReadAll(const char *path, u32 *sizeOut) {
    FILE *f = fopen(path, "rb");
    long len;
    u8 *buf;
    if (f == NULL) return NULL;
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    fseek(f, 0, SEEK_SET);
    buf = (u8 *)malloc((size_t)len + 1);
    if (buf != NULL && fread(buf, 1, (size_t)len, f) != (size_t)len) {
        free(buf);
        buf = NULL;
    }
    fclose(f);
    *sizeOut = (u32)len;
    return buf;
}

static u32 sVariantErrors;

/* Paths are case-insensitive and can have '\\' for '/'. A leading '/' shifts the collision
 * chain's positions, so it is not tested here. */
static void CheckVariant(const char *name, u32 offset, u32 size) {
    char alt[PORT_PATH_MAX];
    size_t i, n = strlen(name);
    u32 o, s;
    for (i = 0; i <= n; i++) {
        char c = name[i];
        if (c >= 'a' && c <= 'z') c = (char)(c - 'a' + 'A');
        else if (c == '/') c = '\\';
        alt[i] = c;
    }
    if (!PortDataBin_Lookup(alt, &o, &s) || o != offset || s != size) {
        if (sVariantErrors++ < 20) fprintf(stderr, "variant mismatch: %s\n", alt);
    }
}

static void Resolve(const char *name) {
    u32 offset, size;
    if (PortDataBin_Lookup(name, &offset, &size)) {
        printf("%08x %8u  %s\n", offset, size, name);
        CheckVariant(name, offset, size);
        sResolved++;
    } else {
        printf("UNRESOLVED %s\n", name);
        sUnresolved++;
    }
}

static int Walk(u32 off, char *prefix, size_t prefixLen, int depth) {
    u32 n, i, p;
    if (depth > 64 || off + 2 > sNdxSize) return 0;
    n = Port_ReadLE16(sNdx + off);
    p = off + 2;
    for (i = 0; i < n; i++) {
        u32 len, child;
        if (p + 2 > sNdxSize) return 0;
        len = Port_ReadLE16(sNdx + p);
        if (p + 2 + len + 4 > sNdxSize || prefixLen + len + 2 >= PORT_PATH_MAX) return 0;
        memcpy(prefix + prefixLen, sNdx + p + 2, len);
        prefix[prefixLen + len] = '\0';
        child = Port_ReadLE32(sNdx + p + 2 + len);
        p += 6 + len;
        if (child != 0) {
            prefix[prefixLen + len] = '/';
            prefix[prefixLen + len + 1] = '\0';
            if (!Walk(child, prefix, prefixLen + len + 1, depth + 1)) return 0;
        } else {
            Resolve(prefix);
        }
        prefix[prefixLen] = '\0';
    }
    return 1;
}

int main(int argc, char **argv) {
    char path[PORT_PATH_MAX];
    char prefix[PORT_PATH_MAX];

    if (argc != 2) {
        fprintf(stderr, "usage: %s <Data dir containing Data.bin/.idx/.ndx>\n", argv[0]);
        return 2;
    }
    if (!PortDataBin_Open(argv[1])) return 1;

    Port_JoinPath(path, sizeof(path), argv[1], "Data.ndx");
    sNdx = ReadAll(path, &sNdxSize);
    if (sNdx == NULL) {
        fprintf(stderr, "cannot read %s\n", path);
        return 1;
    }
    prefix[0] = '\0';
    if (!Walk(0, prefix, 0, 0)) {
        fprintf(stderr, "malformed Data.ndx\n");
        return 1;
    }
    fprintf(stderr, "names: %u  resolved: %u  unresolved: %u  case/slash variant errors: %u\n",
            sResolved + sUnresolved, sResolved, sUnresolved, sVariantErrors);
    free(sNdx);
    PortDataBin_Close();
    return sVariantErrors != 0 ? 1 : 0;
}
