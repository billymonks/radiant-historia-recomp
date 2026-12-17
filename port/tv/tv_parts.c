/* The tv layer's files. Add new ones here and run CMake again. */
#include "tv_parts.h"

#define TV_PARTS(X) \
    X(vram) \
    X(battle) \
    X(field) \
    X(places) \
    X(dual) \
    X(system) \
    X(menus) \
    X(battle_hud)

TV_PARTS(TV_PART)

#define HOOKS(name) tv_hooks_##name,
#define PATCHES(name) tv_patches_##name,
#define RESETS(name) tv_reset_##name,

const TvHook *const tv_hook_tables[] = {TV_PARTS(HOOKS) NULL};
const TvHook *const tv_patch_tables[] = {TV_PARTS(PATCHES) NULL};
const TvResetFn tv_resets[] = {TV_PARTS(RESETS) NULL};
