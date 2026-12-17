/* The module's side of rt_module.h, compiled with the translated code and never into the
 * program. Fills the module's pointers with what the program hands over. */
#ifndef RT_GAME_MODULE
#error "rt_module.c is a game module's file: build it with -DRT_GAME_MODULE, beside the translated code"
#endif

/* RT_IMP marks the pointers' declarations; empty, it turns them into definitions. */
#define RT_IMP
#include "rt_module.h"

#if defined(_WIN32)
#define RT_MODULE_EXPORT __declspec(dllexport)
#elif defined(__GNUC__)
#define RT_MODULE_EXPORT __attribute__((visibility("default")))
#else
#define RT_MODULE_EXPORT
#endif

#define RT_COUNT_IMPORT(name) +1
enum { RT_IMPORT_COUNT = 0 RT_IMPORTS(RT_COUNT_IMPORT) };

RT_MODULE_EXPORT int rh_game_module(const RtModuleHost *host, RtModuleGame *game)
{
    void *const *p;
    if (host->abi != RT_MODULE_ABI || host->size != sizeof(RtModuleHost)) return RT_MODULE_E_ABI;
    if (host->cpuSize != sizeof(Cpu) || host->funcSize != sizeof(RtFunc)) return RT_MODULE_E_LAYOUT;
    if (host->importCount != RT_IMPORT_COUNT) return RT_MODULE_E_IMPORTS;
    p = host->imports;
#define RT_TAKE_IMPORT(name) *(void **)&name##_p = *p++;
    RT_IMPORTS(RT_TAKE_IMPORT)
    game->r9Funcs = r9_funcs;
    game->r9Count = r9_func_count;
    game->r7Funcs = r7_funcs;
    game->r7Count = r7_func_count;
    return RT_MODULE_OK;
}
