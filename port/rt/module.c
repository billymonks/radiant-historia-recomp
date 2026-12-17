/* Loads a game module (rt_module.h). Only in a program without translated code (RT_MODULE_HOST). */
#ifdef RT_MODULE_HOST
#include <stdio.h>
#include <stdlib.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

#include "rt_internal.h"
#include "rt_imports.h"
#include "rt_module.h"

const RtFunc *r9_funcs, *r7_funcs;
int r9_func_count, r7_func_count;

/* What a module is handed, in RT_IMPORTS' order. */
#define RT_GIVE_IMPORT(name) (void *)&name,
static void *const k_imports[] = {RT_IMPORTS(RT_GIVE_IMPORT)};

BOOL rt_module_load(const char *path, char *err, size_t n)
{
    RtModuleHost host;
    RtModuleGame game;
    RtModuleEntry entry;
    int r;
#ifdef _WIN32
    /* path is UTF-8, the process's code page (frontend/rh_pc.manifest) */
    HMODULE lib = LoadLibraryA(path);
    if (lib == NULL) {
        snprintf(err, n, "%s cannot be loaded (error %lu)", path, (unsigned long)GetLastError());
        return FALSE;
    }
    entry = (RtModuleEntry)(void *)GetProcAddress(lib, RT_MODULE_ENTRY);
#else
    void *lib = dlopen(path, RTLD_NOW | RTLD_LOCAL);
    if (lib == NULL) {
        snprintf(err, n, "%s cannot be loaded: %s", path, dlerror());
        return FALSE;
    }
    entry = (RtModuleEntry)dlsym(lib, RT_MODULE_ENTRY);
#endif
    if (entry == NULL) {
        snprintf(err, n, "%s is not a game module (no %s)", path, RT_MODULE_ENTRY);
        return FALSE;
    }
    memset(&game, 0, sizeof game);
    host.abi = RT_MODULE_ABI;
    host.size = sizeof host;
    host.cpuSize = sizeof(Cpu);
    host.funcSize = sizeof(RtFunc);
    host.importCount = sizeof k_imports / sizeof k_imports[0];
    host.imports = k_imports;
    r = entry(&host, &game);
    if (r != RT_MODULE_OK || game.r9Funcs == NULL || game.r7Funcs == NULL || game.r9Count <= 0 || game.r7Count <= 0) {
        snprintf(err, n, "%s was built for another version of this program (%s)", path,
                 r == RT_MODULE_E_ABI ? "its interface" : r == RT_MODULE_E_LAYOUT ? "its structures"
                 : r == RT_MODULE_E_IMPORTS ? "what it is handed" : "its tables");
        return FALSE;
    }
    /* The module is never unloaded, because its tables and names are read in place. */
    r9_funcs = game.r9Funcs;
    r9_func_count = game.r9Count;
    r7_funcs = game.r7Funcs;
    r7_func_count = game.r7Count;
    return TRUE;
}

/* ---- SHA-1 (FIPS 180-1) of the ROM's code ---- */

typedef struct {
    u32 h[5];
    u64 len;
    u8 buf[64];
    int used;
} Sha1;

static u32 rol(u32 v, int s) { return (v << s) | (v >> (32 - s)); }

static void sha1_block(Sha1 *s, const u8 *p)
{
    u32 w[80], a = s->h[0], b = s->h[1], c = s->h[2], d = s->h[3], e = s->h[4];
    int i;
    for (i = 0; i < 16; i++) w[i] = ((u32)p[i * 4] << 24) | (p[i * 4 + 1] << 16) | (p[i * 4 + 2] << 8) | p[i * 4 + 3];
    for (; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    for (i = 0; i < 80; i++) {
        u32 f, k, t;
        if (i < 20) f = (b & c) | (~b & d), k = 0x5A827999u;
        else if (i < 40) f = b ^ c ^ d, k = 0x6ED9EBA1u;
        else if (i < 60) f = (b & c) | (b & d) | (c & d), k = 0x8F1BBCDCu;
        else f = b ^ c ^ d, k = 0xCA62C1D6u;
        t = rol(a, 5) + f + e + k + w[i];
        e = d, d = c, c = rol(b, 30), b = a, a = t;
    }
    s->h[0] += a, s->h[1] += b, s->h[2] += c, s->h[3] += d, s->h[4] += e;
}

static void sha1_update(Sha1 *s, const u8 *p, size_t n)
{
    s->len += n;
    for (; n > 0; n--) {
        s->buf[s->used++] = *p++;
        if (s->used == 64) sha1_block(s, s->buf), s->used = 0;
    }
}

static BOOL hash_part(Sha1 *s, FILE *f, u32 off, u32 size)
{
    u8 chunk[4096];
    if (size == 0 || size > (32u << 20) || fseek(f, (long)off, SEEK_SET) != 0) return FALSE;
    while (size > 0) {
        size_t want = size < sizeof chunk ? size : sizeof chunk;
        if (fread(chunk, 1, want, f) != want) return FALSE;
        sha1_update(s, chunk, want);
        size -= (u32)want;
    }
    return TRUE;
}

BOOL rt_module_code_hash(const char *rom, char hex[41])
{
    static const u8 pad = 0x80, zero = 0;
    Sha1 s = {{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u}, 0, {0}, 0};
    u8 h[0x40], len[8];
    u64 bits;
    FILE *f = fopen(rom, "rb");
    BOOL ok;
    int i;
    if (f == NULL) return FALSE;
#define RD32(o) (h[o] | (h[(o) + 1] << 8) | (h[(o) + 2] << 16) | ((u32)h[(o) + 3] << 24))
    /* the header: the ARM9's offset and size at 0x20 and 0x2C, the ARM7's at 0x30 and 0x3C */
    ok = fread(h, 1, sizeof h, f) == sizeof h && hash_part(&s, f, RD32(0x20), RD32(0x2C)) &&
         hash_part(&s, f, RD32(0x30), RD32(0x3C));
#undef RD32
    fclose(f);
    if (!ok) return FALSE;
    bits = s.len * 8;
    sha1_update(&s, &pad, 1);
    while (s.used != 56) sha1_update(&s, &zero, 1);
    for (i = 0; i < 8; i++) len[i] = (u8)(bits >> (56 - 8 * i));
    sha1_update(&s, len, 8);
    for (i = 0; i < 5; i++) snprintf(hex + i * 8, 9, "%08x", s.h[i]);
    return TRUE;
}

#endif /* RT_MODULE_HOST */
