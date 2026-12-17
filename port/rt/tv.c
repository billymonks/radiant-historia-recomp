/*
 * The tv layer's port block and memory (docs/tv_layer.md, tv_port.h).
 *
 * Translated code calls the tv layer (port/tv) at the places listed in game_data/hooks.txt. With
 * the tv layout off, only those marked `always`.
 *
 * Two regions the DS does not use:
 * - memory at TV_MODULE_BASE for textures the layer makes. Cleared at boot and when a state is
 *   loaded; not in save states.
 * - the port block: values from the port (such as the screen size) and the tv screen registers.
 */
#include <stdlib.h>
#include "rt_internal.h"
#include "tv_port.h"

/* The 2D and 3D engines use the TV_SCREEN_* bits under their HW_TV_* names, so they have to
 * agree. */
typedef char tv_bits_match[(TV_SCREEN_ON == HW_TV_ON && TV_SCREEN_B_UNDER == HW_TV_B_UNDER && TV_SCREEN_OVER_DS == HW_TV_OVER_DS &&
                            TV_SCREEN_DUAL == HW_TV_DUAL && TV_SCREEN_LAYER1 == HW_TV_LAYER1 &&
                            HW_TV_LAYERS(TV_SCREEN_LAYERS_A(TV_LAYER_OBJ) | TV_SCREEN_LAYERS_B(TV_LAYER_BG(2)), 0) ==
                                TV_LAYER_OBJ &&
                            HW_TV_LAYERS(TV_SCREEN_LAYERS_B(TV_LAYER_BG(2)), 1) == TV_LAYER_BG(2))
                               ? 1
                               : -1];

int rt_tv_on;
int rt_tv_skip; /* frames left since TV_PORT_SKIP was last written (main.c) */
int rt_tv_no_world; /* TV_PORT_NO_WORLD (g3d_interp.c) */
/* Size of the memory at TV_MODULE_BASE: the whole window, or less where memory is short
 * (port/dc/Makefile). */
#ifndef RT_TV_MEM_SIZE
#define RT_TV_MEM_SIZE TV_MODULE_SIZE
#endif
#ifdef __GNUC__
__attribute__((aligned(32))) /* bus.c reads it a word at a time */
#endif
u8 rt_tv_mem[RT_TV_MEM_SIZE];
const u32 rt_tv_mem_size = RT_TV_MEM_SIZE;
u8 rt_tv_port[TV_PORT_SIZE];

static void port_u16(u32 off, u16 v)
{
    rt_tv_port[off] = (u8)v;
    rt_tv_port[off + 1] = (u8)(v >> 8);
}

/* TV_PORT_STICK: the host's left stick, set every frame by main.c. */
void rt_tv_set_stick(int x, int y)
{
    x = x < -128 ? -128 : x > 127 ? 127 : x;
    y = y < -128 ? -128 : y > 127 ? 127 : y;
    port_u16(TV_PORT_STICK, (u16)x);
    port_u16(TV_PORT_STICK + 2, (u16)y);
}

#ifndef HW_GPU_EXTERNAL
/* TV_PORT_SIDE, the extra pixels at each side of a wide tv screen (hw_tv_side), and
 * TV_OPTION_UI_WIDE, which puts the HUD at the wide view's edges. Set every frame by
 * main.c. */
void rt_tv_set_side(int side, int uiWide)
{
    u16 opt = (u16)(rt_tv_port[TV_PORT_OPTIONS] | rt_tv_port[TV_PORT_OPTIONS + 1] << 8);
    port_u16(TV_PORT_SIDE, (u16)side);
    port_u16(TV_PORT_OPTIONS, uiWide ? opt | TV_OPTION_UI_WIDE : opt & ~TV_OPTION_UI_WIDE);
}
#endif

/* TV_PORT_TO_TITLE: main.c resets the game to go back to the title. port/tv/system.c acts
 * on it when the logos would start. */
void rt_tv_set_to_title(void)
{
    port_u16(TV_PORT_TO_TITLE, 1);
    port_u16(TV_PORT_TO_TITLE + 2, 0);
}

void rt_tv_reset(void)
{
    memset(rt_tv_mem, 0, sizeof rt_tv_mem);
    memset(rt_tv_port, 0, sizeof rt_tv_port);
    rt_tv_no_world = 0;
    tv_layer_reset();
    port_u16(TV_PORT_WIDTH, HW_TV_W);
    port_u16(TV_PORT_HEIGHT, HW_TV_H);
    {
        /* RH_TV_DUAL=wide shows an event on both screens in one wider view
         * (port/tv/dual.c). By default the camera goes to whoever speaks. */
        const char *dual = getenv("RH_TV_DUAL");
        port_u16(TV_PORT_OPTIONS, dual && strcmp(dual, "wide") == 0 ? TV_OPTION_DUAL_WIDE : 0);
    }
}

static u32 port_u32(u32 off)
{
    return (u32)rt_tv_port[off] | (u32)rt_tv_port[off + 1] << 8 | (u32)rt_tv_port[off + 2] << 16 |
           (u32)rt_tv_port[off + 3] << 24;
}

/* TV_PORT_TEX_WAIT: the backend is still converting textures and keeps showing its last
 * picture. */
void rt_tv_tex_wait(int on)
{
    rt_tv_port[TV_PORT_TEX_WAIT] = (u8)(on != 0);
}

/* off is word aligned; mask selects the bytes written. */
void rt_tv_port_write(u32 off, u32 val, u32 mask)
{
    u32 v;
    int i;
    if (off == TV_PORT_SKIP) rt_tv_skip = 4;
    if (off == TV_PORT_NO_WORLD) rt_tv_no_world = (val & mask) != 0;
    if (off == TV_PORT_SUB_DX) {
        hw_tv_sub_dx = (int)(s32)(val & mask);
        return;
    }
    if (off == TV_PORT_VRAM_TEX || off == TV_PORT_VRAM_PLTT) {
#ifdef HW_GPU_EXTERNAL
        hw_ext_vram_block(off == TV_PORT_VRAM_PLTT, val);
#endif
        return;
    }
    if (off == TV_PORT_DISC_LEN || off == TV_PORT_DISC) {
        v = (port_u32(off) & ~mask) | (val & mask);
        if (off == TV_PORT_DISC) v = io_card_range_ready(v, port_u32(TV_PORT_DISC_LEN)) ? 1 : 0;
        for (i = 0; i < 4; i++) rt_tv_port[off + i] = (u8)(v >> (i * 8));
        return;
    }
    if (off != TV_PORT_SCREEN && off != TV_PORT_VIEWPORT_X && off != TV_PORT_VIEWPORT_Y && off != TV_PORT_TO_TITLE)
        return;
    v = (port_u32(off) & ~mask) | (val & mask);
    for (i = 0; i < 4; i++) rt_tv_port[off + i] = (u8)(v >> (i * 8));
    if (off == TV_PORT_SCREEN) {
        gpu3d_tv_set_screen(v);
    } else if (off == TV_PORT_VIEWPORT_Y) {
        u32 x = port_u32(TV_PORT_VIEWPORT_X);
        gpu3d_tv_set_viewport((int)(x & 0xFFFF), (int)(v & 0xFFFF), (int)(x >> 16), (int)(v >> 16));
    }
}
