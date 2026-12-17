#ifndef PORT_TV_PARTS_H
#define PORT_TV_PARTS_H

/* The tables each part of the tv layer exports: its hooks, its patches and its reset
 * function. */
#include "tv_layer.h"

typedef void (*TvResetFn)(void);
extern const TvHook *const tv_hook_tables[];
extern const TvHook *const tv_patch_tables[];
extern const TvResetFn tv_resets[];

/* Declares tv_hooks_name, tv_patches_name and tv_reset_name. */
#define TV_PART(name) \
    extern const TvHook tv_hooks_##name[]; \
    extern const TvHook tv_patches_##name[]; \
    void tv_reset_##name(void);

#endif
