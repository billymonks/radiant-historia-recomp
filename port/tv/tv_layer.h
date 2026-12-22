#ifndef PORT_TV_LAYER_H
#define PORT_TV_LAYER_H

/*
 * The tv layer makes the game draw for one 320x240 screen. It also has the analog stick and the
 * Dreamcast's waits for the disc and textures.
 *
 * It joins the game's code in two ways, listed in game_data/hooks.txt:
 * - A hook runs at a function's entry (rt_tv_hook). It can replace the function, call it with
 *   tv_call_orig, or decline.
 * - A patch runs at a place inside a function (rt_tv_patch). It can change registers or memory,
 *   then go on there (return 0) or at one of the exits named on its line.
 *
 * Only change where and how things are drawn, never game state, so the layout can be switched at
 * any time and save states work in both. Hooks marked `always` run in every layout. The layer's own
 * variables are not saved; tv_layer_reset clears them.
 */

#include "../rt/rt_internal.h"
#include "tv_port.h"

/* ---- the game's memory (the ARM9's view) ---- */
#define GR32(a) m9_rd32(&rt_cpu9, (u32)(a))
#define GR16(a) m9_rd16u(&rt_cpu9, (u32)(a))
#define GR8(a) m9_rd8(&rt_cpu9, (u32)(a))
#define GRS16(a) ((s32)(s16)GR16(a))
#define GRS8(a) ((s32)(s8)GR8(a))
#define GW32(a, v) m9_wr32(&rt_cpu9, (u32)(a), (u32)(v))
#define GW16(a, v) m9_wr16(&rt_cpu9, (u32)(a), (u32)(v))
#define GW8(a, v) m9_wr8(&rt_cpu9, (u32)(a), (u32)(v))

/* TRUE with the Spanish translation, by the checksum in the cartridge header's copy in RAM */
#ifdef RT_ROM_PATCHED
#define TV_SPANISH() (GR16(0x027FFF5Eu) == 0x9D5E)
#else
#define TV_SPANISH() FALSE
#endif

/* ---- calls into the game's code ---- tv_call calls the function at fn with up to eight
 * arguments and returns r0 (tv_call64: r0 | r1 << 32). Other registers and the flags are
 * restored, so a patch can call from the middle of a function. tv_call_orig calls the function
 * whose hook is running, past the hook. */
u32 tv_callv(Cpu *c, u32 fn, int n, const u32 *args);
u64 tv_callv64(Cpu *c, u32 fn, int n, const u32 *args);
u32 tv_call_origv(Cpu *c, u32 fn, int n, const u32 *args);
#define TV_ARGS(...) (sizeof((u32[]){__VA_ARGS__}) / sizeof(u32)), ((const u32[]){__VA_ARGS__})
#define tv_call(c, fn, ...) tv_callv((c), (fn), TV_ARGS(__VA_ARGS__))
#define tv_call0(c, fn) tv_callv((c), (fn), 0, NULL)
#define tv_call64(c, fn, ...) tv_callv64((c), (fn), TV_ARGS(__VA_ARGS__))
#define tv_call_orig(c, fn, ...) tv_call_origv((c), (fn), TV_ARGS(__VA_ARGS__))
#define tv_call_orig0(c, fn) tv_call_origv((c), (fn), 0, NULL)

/* Ends a hook that has done the function's job: returns to the caller with r0 = result. */
static inline u32 tv_return(Cpu *c, u32 result)
{
    c->r[0] = result;
    return c->r[14] & ~1u;
}
/* Argument n, from 0, of the function whose entry is hooked. */
static inline u32 tv_arg(Cpu *c, int n) { return n < 4 ? c->r[n] : GR32(c->r[13] + 4 * (u32)(n - 4)); }

/* ---- the tv screen ---- */
s32 Tv_Width(void);  /* 320 */
s32 Tv_Height(void); /* 240 */
#define TV_MARGIN_X ((Tv_Width() - 256) / 2)
#define TV_MARGIN_Y ((Tv_Height() - 192) / 2)
/* On a wide screen the frame is Tv_Side() pixels wider at each side. It is 0 at 4:3 and on
 * screens that stay 4:3. Tv_UiSide() is the same while the HUD is expanded, else 0. */
s32 Tv_Side(void);
s32 Tv_UiSide(void);
#define TV_VIEW_WIDTH (Tv_Width() + 2 * Tv_Side())
#define TV_VIEW_MARGIN_X (TV_MARGIN_X + Tv_Side())
u32 Tv_Options(void); /* TV_OPTION_* */
void Tv_SetScreen(u32 screen); /* TV_PORT_SCREEN: makes this a tv frame with these layers */
void Tv_SetViewport(s32 x1, s32 y1, s32 x2, s32 y2);
void Tv_Port(u32 off, u32 val); /* writes any other register of the port block (tv_port.h) */
u32 Tv_PortRead(u32 off);

/* Tv_Push moves the 2D drawn next by (dx, dy) tv pixels until Tv_Pop. Tv_PushFullScreen
 * stretches the DS screen over the tv's view instead. */
void Tv_Push(s32 dx, s32 dy);
void Tv_Pop(void);
void Tv_PushFullScreen(void);

/* ---- the layer's tables ---- */
typedef u32 (*TvFn)(Cpu *c);
typedef struct TvHook {
    u32 addr;
    TvFn fn;
    int always; /* run in every layout, not only the tv's */
} TvHook;
#define TV_HOOKS_END {0, NULL, 0}

#endif /* PORT_TV_LAYER_H */
