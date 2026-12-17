#ifndef PORT_RT_MODULE_H
#define PORT_RT_MODULE_H

/*
 * The game module: the translated code as a shared library, built on the player's machine from
 * their ROM (docs/build_from_rom.md).
 *
 * It exports one function, rh_game_module, which takes pointers to the runtime in RT_IMPORTS' order
 * (rt_imports.h) and returns the function tables. The structure sizes passed along catch a module
 * built from other headers.
 */
#include "rt.h"

/* Increase this with every change to what is handed over or back (rt_imports.h, Cpu,
 * RtFunc, these structures), and with a translator change that makes old modules wrong. A
 * new helper in rt.h is compiled into the module and does not need it. */
#define RT_MODULE_ABI 3

typedef struct RtModuleHost {
    u32 abi;         /* RT_MODULE_ABI */
    u32 size;        /* sizeof(RtModuleHost) */
    u32 cpuSize;     /* sizeof(Cpu) */
    u32 funcSize;    /* sizeof(RtFunc) */
    u32 importCount; /* entries in imports */
    void *const *imports;
} RtModuleHost;

typedef struct RtModuleGame {
    const RtFunc *r9Funcs, *r7Funcs;
    int r9Count, r7Count;
} RtModuleGame;

/* The module's export. Returns 0, or why it cannot be used (RT_MODULE_E_*). */
#define RT_MODULE_ENTRY "rh_game_module"
typedef int (*RtModuleEntry)(const RtModuleHost *host, RtModuleGame *game);
enum { RT_MODULE_OK = 0, RT_MODULE_E_ABI, RT_MODULE_E_LAYOUT, RT_MODULE_E_IMPORTS };

#ifdef RT_MODULE_HOST
/* The program's side (module.c). */
/* Loads the module at path and takes its tables. Returns FALSE with the reason in err. */
BOOL rt_module_load(const char *path, char *err, size_t n);
/* The SHA-1 of the ROM's ARM9 and ARM7 code as stored, as 40 hex digits and a 0. A module
 * is made from that code and filed under this hash. Returns FALSE if the file is not a DS
 * ROM or cannot be read. */
BOOL rt_module_code_hash(const char *rom, char hex[41]);
/* The hash for the Radiant Historia (USA) dump, the one the translator's function list
 * fits. */
#define RT_MODULE_CODE_SHA1 "b3fa9c1e60ca67904dddcdf6d24513ad6735f480"
#endif

#endif /* PORT_RT_MODULE_H */
