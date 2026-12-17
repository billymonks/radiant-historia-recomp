#ifndef TV_TV_PORT_H
#define TV_TV_PORT_H

/* The port block: addresses shared by the tv layer (port/tv) and port/rt/tv.c. See
 * docs/tv_layer.md. The DS has nothing at these addresses, so the original game never touches
 * them. */

/* Memory the game's hardware can read for the tv layer (RT_TV_MEM_SIZE of it, port/rt/tv.c). */
#define TV_MODULE_BASE 0x0C000000
#define TV_MODULE_SIZE 0x00100000

/* Port block: values the port keeps up to date for tv code to read, and the tv screen
 * registers tv code writes. Writes elsewhere are ignored. Access it with 32-bit stores. */
#define TV_PORT_BASE 0x0D000000
#define TV_PORT_SIZE 0x100
#define TV_PORT_WIDTH 0x00  /* u16, read only: width of the tv screen (320) */
#define TV_PORT_HEIGHT 0x02 /* u16, read only: height of the tv screen (240) */
#define TV_PORT_OPTIONS 0x04 /* u16, read only: the player's choices (TV_OPTION_*) */
/* u16, read only: the pixels a wide screen adds at each side of the 320 (0 for 4:3, always on
 * the Dreamcast). The field, battles and the world map are drawn that much wider
 * (TV_SCREEN_SIDE), other screens stay 320 wide. May change between frames. */
#define TV_PORT_SIDE 0x06
/* A field event drawn on both DS screens (port/tv/dual.c): both in one wider view, not the
 * camera going to whoever speaks. */
#define TV_OPTION_DUAL_WIDE 0x1
/* A wide screen's HUD (the PC's ui setting): in the field, battles and on the world map, what
 * stands at the 320's left or right edge stands at the wide view's (Tv_UiSide); may change
 * between frames. Never set on the Dreamcast. */
#define TV_OPTION_UI_WIDE 0x2

/*
 * u32: draw this frame for the tv screen. Write it every frame, before SWAP_BUFFERS, which takes
 * and clears it. Frames without it show the DS screens.
 *
 * The tv screen is 320x240, with DS pixel (0, 0) at (32, 24). Engine B is drawn over engine A
 * (TV_SCREEN_B_UNDER swaps them), without its backdrop.
 *
 * TV_SCREEN_SIDE(n): n more pixels at each side (TV_PORT_SIDE): 320 + 2n by 240, DS pixel (0, 0) at
 * (32 + n, 24).
 */
#define TV_PORT_SCREEN 0x10
#define TV_SCREEN_ON 0x1
#define TV_SCREEN_B_UNDER 0x2
#define TV_SCREEN_OVER_DS 0x4 /* the engine drawn over shows only over the DS screen (tv 32-287 x 24-215) */
/* Dual 3D (each DS screen's 3D drawn on alternate frames): the tv frame is the last list of
 * each layer, layer 0 first and layer 1 over it. Engine B, the other screen's capture, is
 * usually hidden. */
#define TV_SCREEN_DUAL 0x8
#define TV_SCREEN_LAYER1 0x10
#define TV_SCREEN_LAYERS_A(m) ((m) << 8)  /* engine A layers shown: TV_LAYER_* */
#define TV_SCREEN_LAYERS_B(m) ((m) << 16) /* engine B layers shown */
#define TV_SCREEN_SIDE(n) ((u32)(n) << 24)   /* a wide screen: n pixels more at each side */
#define TV_LAYER_BG(n) (1 << (n))
#define TV_LAYER_OBJ 0x10
#define TV_LAYER_ALL 0x1F

/*
 * 3D viewport on the tv screen, like the VIEWPORT command (y from the bottom) but in tv pixels: x 0
 * to 319 (more on a wide screen), y 0 to 239. Writing TV_PORT_VIEWPORT_Y sets it for the polygons
 * that follow, also in later frames, until it is written again or a frame that is not a tv screen
 * is swapped. The game's own VIEWPORT commands do not change it.
 */
#define TV_PORT_VIEWPORT_X 0x14 /* u32: x1 | x2 << 16 */
#define TV_PORT_VIEWPORT_Y 0x18 /* u32: y1 | y2 << 16 */

/* u32, written in each frame the battle draws its skip badge (a dialogue that X skips): the
 * port takes the pad's top button for the game's X then (port/rt/xbox_buttons.c). */
#define TV_PORT_SKIP 0x1C

/* u32: nonzero while the projection tv code last sent for NNS_G3dGlbFlushP puts every vertex
 * outside the view (a world under a screen that covers it, port/tv/battle.c). The port need
 * not run the models drawn with it. */
#define TV_PORT_NO_WORLD 0x20

/* u32, read only, kept in every layout: the pad's left stick, x in the low half and y in the
 * high half, each an s16 from -128 to 127 (right and down positive, 0 at rest). The field's
 * player moves by it (port/tv/system.c). */
#define TV_PORT_STICK 0x24

/* u32, kept in every layout: nonzero when the port has reset the game to go back to the
 * title (its reset chord, port/rt/main.c). The logos' state (port/tv/system.c) writes 0 to take it
 * and goes to the title without the logos and the intro. */
#define TV_PORT_TO_TITLE 0x28

/* The disc (port/tv/system.c). Write a read's length to TV_PORT_DISC_LEN, then its offset in the
 * ROM to TV_PORT_DISC. Reading TV_PORT_DISC then gives nonzero if those bytes are in memory. If
 * it gives 0 the read would have to wait, and the block is being fetched. Always nonzero on the
 * PC. */
#define TV_PORT_DISC_LEN 0x2C
#define TV_PORT_DISC 0x30

/* u32, read only, in every layout: nonzero while the last picture stays up because the next
 * one's textures are not ready (the Dreamcast, during a load). The main loop waits
 * (port/tv/system.c), or frames would never be shown. Always 0 on the PC. */
#define TV_PORT_TEX_WAIT 0x34

/* u32 each, in every layout: a block of texture or palette memory the game has just placed
 * (port/tv/vram.c). Write its key (NNSGfdTexKey or NNSGfdPlttKey) to TV_PORT_VRAM_TEX or
 * TV_PORT_VRAM_PLTT. The Dreamcast uses it to convert known textures early. Nothing on the PC. */
#define TV_PORT_VRAM_TEX 0x38
#define TV_PORT_VRAM_PLTT 0x3C

/* s32, in tv pixels: moves engine B's sprites and windows to the right in a tv frame. Used for
 * the battle's turn order in the wide HUD, because OAM and the window registers do not reach
 * that far. */
#define TV_PORT_SUB_DX 0x40

#endif /* TV_TV_PORT_H */
