/*
 * Tells the port about each texture and palette block the game allocates during a load, so the
 * Dreamcast (port/dc/pvr_gpu.c) can convert textures it knows before they are drawn. The PC ignores
 * it.
 *
 * The game's two allocating functions each place a block plainly or as a named, shared one. Right
 * after each, the block's key (place and size, 0 if none) goes to the port. Finding a shared block
 * again is not reported.
 */
#include "tv_parts.h"

/* The plain way: the key is in r0 at the function's return. */
static u32 tex_plain(Cpu *c)
{
    if (c->r[0]) Tv_Port(TV_PORT_VRAM_TEX, c->r[0]);
    return 0;
}

static u32 pltt_plain(Cpu *c)
{
    if (c->r[0]) Tv_Port(TV_PORT_VRAM_PLTT, c->r[0]);
    return 0;
}

/* The shared way: the key is in r4 once the block is in the shared list. */
static u32 tex_shared(Cpu *c)
{
    if (c->r[4]) Tv_Port(TV_PORT_VRAM_TEX, c->r[4]);
    return 0;
}

static u32 pltt_shared(Cpu *c)
{
    if (c->r[4]) Tv_Port(TV_PORT_VRAM_PLTT, c->r[4]);
    return 0;
}

const TvHook tv_hooks_vram[] = {TV_HOOKS_END};
const TvHook tv_patches_vram[] = {
    {0x0210EE84, tex_plain, 1},
    {0x0210EEE8, tex_shared, 1},
    {0x0210EFB0, pltt_plain, 1},
    {0x0210F014, pltt_shared, 1},
    TV_HOOKS_END,
};

void tv_reset_vram(void) {}
