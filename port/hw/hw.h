#ifndef PORT_HW_H
#define PORT_HW_H

/*
 * DS hardware model (docs/pc_runtime.md). The bus in port/rt/bus.c and io.c passes each I/O
 * register to the module that owns it. The modules only see this header.
 *
 * I/O accesses are 32-bit aligned. `mask` has the bits being written: reg = (reg & ~mask) | (val &
 * mask). Reads return the whole word.
 *
 * hw_now() is the global clock in ARM7 cycles (33.513982 MHz; the ARM9 runs at twice that). A
 * scanline is 2130 cycles, a frame 263 lines or 560190 cycles.
 */

#include <types.h>

/* RT_IMP marks what translated code calls and reads (port/rt/rt_imports.h). It is extern, except
 * in a game module, where these names stand for pointers. */
#ifndef RT_IMP
#define RT_IMP extern
#endif

#define HW_ARM9 0
#define HW_ARM7 1

/* RT_HOT: functions called all the time, kept in one section (.sub0) so they cannot evict each
 * other from the Dreamcast's 8 KB instruction cache. RT_HOTP: the same without alignment, for
 * small functions that fill the gaps.
 *
 * RT_HOTDATA: small variables those functions use (.sub1), placed so they do not share operand
 * cache lines with the hot code's constants.
 *
 * Both sections must stay under 8 KB; the Makefile checks. */

/* RT_UNLIKELY: a condition that is almost never true. HW_NOINLINE: a function kept out of its
 * callers. */
#if defined(__GNUC__)
#define RT_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define HW_NOINLINE __attribute__((noinline))
#else
#define RT_UNLIKELY(x) (x)
#define HW_NOINLINE __declspec(noinline)
#endif
#if defined(_arch_dreamcast) && !defined(RT_NO_HOT)
#define RT_HOT __attribute__((section(".sub0"), aligned(32)))
#define RT_HOTP __attribute__((section(".sub0")))
#define RT_HOTDATA __attribute__((section(".sub1")))
#else
#define RT_HOT
#define RT_HOTP
#define RT_HOTDATA
#endif
/* RT_LATE: host code for one kind of scene, such as a menu's text or a load's copies, in a
 * section after the rest. Changes to it then do not move the code that every scene runs in the
 * instruction cache. */
#if defined(_arch_dreamcast) && !defined(RT_NO_HOT)
#define RT_LATE __attribute__((section(".late"), noinline))
#else
#define RT_LATE
#endif
/* RT_SPRITE: the code that draws a sprite quad (rt_quad_draw), at the start of the instruction
 * cache (.sub2.a). Only the scheduler shares those lines, and it does not run while quads are
 * drawn. The geometry engine's part is in RT_QUADB and RT_QUADC (gpu3d.c). */
#if defined(_arch_dreamcast) && !defined(RT_NO_HOT)
#define RT_SPRITE __attribute__((section(".sub2.a"), noinline))
#else
#define RT_SPRITE
#endif
/* RT_COUNTERS: the counters of docs/pc_runtime.md (RH_GXSTAT, RH_EPISODES and the I/O registers
 * of RH_FNPROF). They are in the busiest paths, so the Dreamcast build has them only with
 * RT_DEFINES="-DRT_COUNTERS -DRT_NO_HOT"; the hot section has no room for them. */
#if !defined(_arch_dreamcast) && !defined(RT_COUNTERS)
#define RT_COUNTERS
#endif
/* RT_FN_ATTR, on every translated function, aligns it to a cache line of the Dreamcast (32
 * bytes). Otherwise a change in the size of one function would move all the code after it against
 * the lines. (-falign-functions does nothing at -Os.) */
#if defined(_arch_dreamcast) && !defined(RT_NO_ALIGN)
#define RT_FN_ATTR __attribute__((aligned(32)))
#else
#define RT_FN_ATTR
#endif

#define HW_CYCLES_PER_LINE 2130
#define HW_LINES_PER_FRAME 263
#define HW_CYCLES_PER_FRAME (HW_CYCLES_PER_LINE * HW_LINES_PER_FRAME)
#define HW_CLOCK_HZ 33513982

/* ---- Memory owned by the core ---- */

#define HW_MAIN_RAM_SIZE (4u << 20)
#ifdef RT_MMU
extern u8 *hw_main_ram; /* 0x02000000, mirrored up to 0x02FFFFFF (allocated in port/dc/dc_mmu.c) */
#else
RT_IMP u8 hw_main_ram[HW_MAIN_RAM_SIZE]; /* 0x02000000, mirrored up to 0x02FFFFFF */
#endif
extern u8 hw_palette[0x800];             /* 0x05000000: A BG, A OBJ, B BG, B OBJ (0x200 each) */
extern u8 hw_oam[0x800];                 /* 0x07000000: engine A 0x400, engine B 0x400 */

/* VRAM banks A-I stored back to back. */
#define VRAM_A_OFS 0x00000
#define VRAM_B_OFS 0x20000
#define VRAM_C_OFS 0x40000
#define VRAM_D_OFS 0x60000
#define VRAM_E_OFS 0x80000 /* 64 KB */
#define VRAM_F_OFS 0x90000 /* 16 KB */
#define VRAM_G_OFS 0x94000 /* 16 KB */
#define VRAM_H_OFS 0x98000 /* 32 KB */
#define VRAM_I_OFS 0xA0000 /* 16 KB */
#define VRAM_TOTAL 0xA4000
extern u8 hw_vram[VRAM_TOTAL];

/* ---- Interrupts (REG_IF bit numbers) ---- */

#define IRQ_VBLANK 0
#define IRQ_HBLANK 1
#define IRQ_VCOUNT 2
#define IRQ_TIMER0 3
#define IRQ_TIMER1 4
#define IRQ_TIMER2 5
#define IRQ_TIMER3 6
#define IRQ_RTC 7 /* ARM7 */
#define IRQ_DMA0 8
#define IRQ_DMA1 9
#define IRQ_DMA2 10
#define IRQ_DMA3 11
#define IRQ_KEYPAD 12
#define IRQ_IPC_SYNC 16
#define IRQ_IPC_SEND_EMPTY 17
#define IRQ_IPC_RECV_NOT_EMPTY 18
#define IRQ_CARD_DONE 19
#define IRQ_CARD_IREQ 20
#define IRQ_GXFIFO 21 /* ARM9 */
#define IRQ_LID 22    /* ARM7 */
#define IRQ_SPI 23    /* ARM7 */
#define IRQ_WIFI 24   /* ARM7 */

void hw_irq_raise(int cpu, int bit);

/* ---- Clock ---- */

u64 hw_now(void);

/* ---- Bus access for devices that read memory themselves (display capture, debug) ---- */

u32 hw_read32(int cpu, u32 addr);
u16 hw_read16(int cpu, u32 addr);
void hw_write16(int cpu, u32 addr, u16 val);

/* ---- Host input, set once per frame by the runtime ---- */

typedef struct HwInput {
    u16 keys;      /* PORT_KEY_* bits (port/input.h): 1 = held */
    BOOL penDown;  /* touch screen pressed */
    int penX;      /* 0-255 */
    int penY;      /* 0-191 */
    BOOL lidClosed;
} HwInput;
extern HwInput hw_input;

/* ==================================================================== */
/* Device modules. Each implements init/reset and its I/O range.        */
/* ==================================================================== */

/* ---- VRAM bank controller (hw/vram.c): VRAMCNT_A-I 0x04000240-0x04000249, WRAMCNT 0x04000247 ---- */

void vram_reset(void);
u32 vram_read32(u32 addr);
void vram_write32(u32 addr, u32 val, u32 mask);
/* CPU view of 0x06000000-0x06FFFFFF, on either CPU. NULL for unmapped addresses. */
u8 *vram_cpu_ptr(int cpu, u32 addr);
/* Engine views; offset is relative to the start of each region. NULL if unmapped. */
u8 *vram_bg_ptr(int engine, u32 offset);     /* engine 0 = A (512 KB), 1 = B (128 KB) */
u8 *vram_obj_ptr(int engine, u32 offset);    /* A 256 KB, B 128 KB */
u8 *vram_bg_extpal_ptr(int engine, u32 offset);  /* 32 KB: slots 0-3, 8 KB each */
u8 *vram_obj_extpal_ptr(int engine, u32 offset); /* 8 KB */
u8 *vram_tex_ptr(u32 offset);    /* 3D texture image, slots 0-3 (512 KB) */
u8 *vram_texpal_ptr(u32 offset); /* 3D texture palette, slots 0-5 (96 KB) */
u8 *vram_lcdc_ptr(u32 offset);   /* LCDC view (0x06800000 + offset), for capture */
/* Shared WRAM: which CPU sees which 16 KB half (WRAMCNT). */
u8 *vram_shared_wram_ptr(int cpu, u32 addr);
extern u8 hw_wramcnt; /* WRAMCNT (bits 0-1) */
extern u8 hw_shared_wram[0x8000];

/* ---- The tv screen (tv layout, docs/tv_layer.md) ----
 * Tv code can ask for a frame to be drawn for one 320x240 screen (TV_PORT_SCREEN in tv_port.h,
 * same bits as HW_TV_* below). The 3D engine takes the request at SWAP_BUFFERS. The 2D engines
 * then also draw 320-pixel lines, with DS pixel (0, 0) at HW_TV_ORIGIN, engine B over engine A.
 * Rows above and below the DS lines use the nearest line's registers. The DS screens are still
 * rendered, and show the middle 256x192 of the 3D.
 *
 * hw_tv_scale (rh_pc --hires) renders the 3D at that multiple; 2D pixels are repeated. The
 * viewport stays in 320x240 pixels. The buffers are sized for HW_TV_MAX_SCALE. */
#define HW_TV_W 320
#define HW_TV_H 240
/* A wide tv frame (the PC's aspect setting) has HW_TV_SIDE(bits) more pixels at each side, and
 * DS pixel (0, 0) is at (HW_TV_ORIGIN_X + side, HW_TV_ORIGIN_Y). hw_tv_side is the side tv code
 * is told to draw (TV_PORT_SIDE), set between frames. HW_TV_SIDE_MAX is the most
 * TV_SCREEN_SIDE's 7 bits hold (574 pixels, 2.39:1). A sprite's x only reaches DS pixel 383;
 * hw_tv_sub_dx moves all of engine B to get further right. The Dreamcast always draws 320. */
#ifdef HW_GPU_EXTERNAL
#define HW_TV_SIDE_MAX 0
#define HW_TV_SIDE(bits) 0
#define hw_tv_side 0
#else
#define HW_TV_SIDE_MAX 127
#define HW_TV_SIDE(bits) ((int)(((bits) >> 24) & 0x7F) > HW_TV_SIDE_MAX ? HW_TV_SIDE_MAX : (int)(((bits) >> 24) & 0x7F))
extern int hw_tv_side;
#endif
/* TV_PORT_SUB_DX: how many pixels engine B's sprites and windows are moved right in a tv frame. */
extern int hw_tv_sub_dx;
#define HW_TV_WMAX (HW_TV_W + 2 * HW_TV_SIDE_MAX)
#define HW_TV_FRAME_W(bits) (HW_TV_W + 2 * HW_TV_SIDE(bits))
#ifndef HW_TV_MAX_SCALE
#define HW_TV_MAX_SCALE 4 /* the Dreamcast build sets 1 */
#endif
/* 1 (320x240, the default) to HW_TV_MAX_SCALE. It may change between frames; gpu3d then projects
 * the list again. The software renderer clamps it at the start of a frame, and RH_TV_SCALE=N
 * overrides it. */
extern int hw_tv_scale;
/* Texture filter of the software 3D renderer. RH_TEX_FILTER=N overrides the setting.
 *   0 (default): nearest, as on the DS
 *   1: bilinear for textures that repeat in S or T (floors, walls, ground). Sprites, portraits
 *      and text stay sharp. The Dreamcast does the same (port/dc/pvr_gpu.c, world_texture).
 *   2: bilinear for all 3D textures */
extern int hw_tex_filter;
#ifndef HW_GPU_EXTERNAL
/* Nonzero: more precise geometry than the DS's. The DS rounds every product and puts vertices on
 * whole pixels, so slow camera moves wobble. With this set the engine also keeps its matrices in
 * double precision, vertices keep the fraction of their pixel, and MTX_LookAt's camera matrix is
 * used unrounded (hw_mtx_lookat). The DS's own matrices are still kept for the game to read. 0
 * is the default. */
extern int hw_precise_geom;
/* The arguments of the game's MTX_LookAt (fx32), from which hw_precise_geom computes the matrix
 * unrounded. When the geometry engine loads or multiplies a matrix that is this one rounded, the
 * precise copy takes the unrounded one. Called by port/rt/natives_lib.c. */
void hw_mtx_lookat(const s32 eye[3], const s32 up[3], const s32 target[3]);
/* Nonzero (the default): a hardware renderer cuts the frame's sides, not the geometry engine
 * (gpu3d.c, GX_SIDE_GUARD), as GPU3D_SIDES_BY_RENDERER does on the Dreamcast. */
extern int hw_guard_band;
/* Frame interpolation (rh_pc --frame-rate, hardware renderers only). Nonzero: the geometry
 * engine keeps each list's polygons and finds them again in the next list, and
 * gpu3d_interp_present draws frames between the two (HwAccel.render3d_ip). The game sees no
 * difference. */
extern int hw_interp;
/* Motion vectors for FSR 3 and 4. Needs hw_interp. Bit 0: every picture with 3D goes through
 * render3d_ip and says where each vertex was in the picture before (HwAccelList.prev). Bit 1: no
 * pictures in between, for the game's own frame rate. Lists with only 2D are shown as render3d
 * drew them. */
extern int hw_motion;
/* With hw_interp: interpolate 2D polygons too (those without perspective, w = 1). Set by the
 * runtime during battles, where characters, numbers and the HUD are drawn this way. Not for
 * menus: their text is in the 2D layers, which are not interpolated. */
extern int hw_interp_flat;
/* With hw_interp: the dual 3D is one scene, an event on both DS screens.
 * HW_INTERP_EVENT: its 2D polygons (portraits, emotes) are interpolated too.
 * HW_INTERP_EVENT_PAN: the tv layer is moving the view between the two screens, by up to 36
 * lines a list. That is not a camera cut, and is subtracted before the lists are compared.
 * With either bit a hardware renderer's frame is not captured for the other DS screen (gpu2d.c).
 * Set by the runtime every frame. */
extern int hw_interp_event;
#define HW_INTERP_EVENT 1
#define HW_INTERP_EVENT_PAN 2
/* Called before a present, with the time since the last V-blank as a fraction (0 to 1) of a
 * frame. The backend shows the 3D of that moment, or without interpolation the frame as it is. */
void gpu3d_interp_present(double frac);
#endif
#define HW_TV_ORIGIN_X 32
#define HW_TV_ORIGIN_Y 24
#define HW_TV_ON 0x1
#define HW_TV_B_UNDER 0x2
#define HW_TV_OVER_DS 0x4 /* the engine drawn on top shows only within the DS screen's 256x192 */
/* Dual 3D (the game draws each screen's 3D on alternate frames): the tv frame consists of the
 * last list of each layer, layer 0 first and layer 1 over it with its own depth buffer. */
#define HW_TV_DUAL 0x8
#define HW_TV_LAYER1 0x10
#define HW_TV_LAYERS(bits, engine) (((bits) >> ((engine) ? 16 : 8)) & 0x1F)

/* ---- Worker threads (hw/parallel.c) ----
 * hw_parallel_for runs fn(0) to fn(n - 1) on the host's cores and returns when all are done.
 * Each call must only write its own data. One thread per core, or RH_3D_THREADS=N. */
typedef void (*HwTaskFn)(int index, void *user);
void hw_parallel_for(int n, HwTaskFn fn, void *user);
int hw_parallel_threads(void);

/* ---- 2D engines and display (hw/gpu2d.c) ----
 * Engine A 0x04000000-0x0400006F, engine B 0x04001000-0x0400106F, POWCNT1 0x04000304.
 * (DISPSTAT/VCOUNT 0x04000004-0x04000007 belong to the core, not to this module.)
 */
void gpu2d_reset(void);
u32 gpu2d_read32(u32 addr);
void gpu2d_write32(u32 addr, u32 val, u32 mask);
/* Renders scanline y (0-191) of both engines into the output framebuffers. */
void gpu2d_render_line(int y);
void gpu2d_render_lines(int y0, int y1); /* y0 to y1 - 1, if no register changes between */
/* Called at the start of V-blank (line 192) and when line 0 starts. */
void gpu2d_vblank(void);
void gpu2d_frame_start(void);
/* 256x192 BGR555 frames: screen 0 = top, 1 = bottom (POWCNT1 bit 15 decides which engine). */
const u16 *gpu2d_framebuffer(int screen);
/* The tv screen of the last frame, or NULL if that was not a tv frame: gpu2d_tv_width() x HW_TV_H
 * BGR555 pixels, both times hw_tv_scale. */
const u16 *gpu2d_tv_frame(void);
/* The width of that tv screen in tv pixels: 320, or more on a wide screen */
int gpu2d_tv_width(void);

/* ---- 3D engine (hw/gpu3d.c): 0x04000060 DISP3DCNT, 0x04000320-0x040006A3 ----
 * The bus routes 0x04000060-0x04000063 here even though it sits in engine A's range.
 */
void gpu3d_reset(void);
u32 gpu3d_read32(u32 addr);
#ifdef RT_COUNTERS
extern u32 gpu3d_read_lr; /* RH_GXSTAT: the ARM9's lr at a read of the 3D registers (io.c) */
#endif
void gpu3d_write32(u32 addr, u32 val, u32 mask);
/* n words written to GXFIFO one after another, as n gpu3d_write32 calls would (DMA) */
void gpu3d_fifo_words(const u32 *w, u32 n);
/* n commands with one parameter each. FALSE, with nothing done, while an earlier command written
 * to a port or the FIFO still waits for parameters. */
BOOL gpu3d_cmds1(const u8 *cmd, const u32 *v, int n);
/* A textured quad. q holds x, y, depth, width, height and the four texture coordinate words of the
 * corners. With cull, a quad outside the view is dropped. FALSE as for gpu3d_cmds1. */
BOOL gpu3d_quad(const u32 *q, BOOL cull);
/* Whether the unit square is outside the view under the current matrices */
BOOL gpu3d_unit_quad_hidden(void);
void gpu3d_cmd_words(const u32 *w, u32 n); /* built by the caller, not a display list */
/* Start of V-blank (line 192): latches the polygon list closed by SWAP_BUFFERS. */
BOOL gpu3d_vblank(void);
/* Line 214: renders the latched list, as the hardware does during V-blank. */
void gpu3d_render(void);
/* Rendered line for BG0: color BGR555 and alpha 0-31 (alpha 0 = transparent). */
void gpu3d_get_line(int y, u16 *color, u8 *alpha);
/* The tv screen registers (TV_PORT_SCREEN, TV_PORT_VIEWPORT_*), forwarded by port/rt/tv.c */
void gpu3d_tv_set_screen(u32 bits);
void gpu3d_tv_set_viewport(int x1, int y1, int x2, int y2);
/* HW_TV_* bits of the frame being shown, 0 if it is not a tv screen */
u32 gpu3d_tv_shown(void);
/* Line y (0 to HW_TV_H * hw_tv_scale - 1) of the frame being shown, on the tv screen:
 * HW_TV_FRAME_W(gpu3d_tv_shown()) * hw_tv_scale pixels. A DS screen's frame is placed at
 * (HW_TV_ORIGIN_X, HW_TV_ORIGIN_Y) with transparent pixels around it. */
void gpu3d_get_tv_line(int y, u16 *color, u8 *alpha);

/* ---- External renderer (HW_GPU_EXTERNAL: the Dreamcast, port/dc/pvr_gpu.c) ----
 * The engines keep their registers, lists and timing but draw nothing. At V-blank gpu2d hands
 * over the registers in bands of lines that share them, the palettes and OAM. At line 214 gpu3d
 * hands over its list. There is no display capture, and gpu2d_framebuffer and gpu3d_get_line
 * have nothing to draw.
 *
 * HwVtx and HwPoly are the vertices and polygons of a list, in screen space. */
#ifdef HW_GPU_EXTERNAL
/* A polygon's vertices are in triangle strip order, as the PowerVR takes them: 0, 1, n-1, 2,
 * n-2... Corner i of n is at HW_STRIP_POS(i, n). */
#define HW_STRIP_POS(i, n) ((i) == 0 ? 0 : 2 * (i) <= (n) ? 2 * (i) - 1 : 2 * ((n) - (i)))
typedef struct HwVtx {
    float x, y; /* whole DS pixels, or render pixels for a tv list (tvVp) */
    float u, v; /* texture coordinates, 0 to 1 across the texture */
    float z;    /* 1 / clip w */
    u32 argb;   /* 8-bit color, alpha from the polygon */
    float d;    /* z-buffer depth, 0 to 32767 */
} HwVtx;
/* Each projection the game draws with makes a depth class, within which depth follows from w in
 * the same way (Hw3dList.depA, depB). HW_DEPTH_NONE: the polygon is in none of the classes. */
#define HW_DEPTH_CLASSES 8
#define HW_DEPTH_NONE 255
typedef struct HwPoly {
    u32 attr;
    u32 tex;
    u32 pltt;
    int v0;
    u8 nv;
    u8 front;
    u8 tvVp;
    u8 cls; /* depth class, or HW_DEPTH_NONE */
    s16 ymin, ymax;
    float x0, y0, x1, y1; /* bounding box, in the vertices' pixels */
} HwPoly;
#else
typedef struct HwVtx {
    s32 x, y; /* whole DS pixels, or render pixels for a tv list */
    s32 z;    /* z-buffer depth, 24 bit */
    s32 w;    /* clip w (20.12) */
    s32 col[3]; /* 6-bit color with 4 fraction bits */
    s32 tc[2];  /* S, T (12.4) */
} HwVtx;
typedef struct HwPoly {
    u32 attr;
    u32 tex;
    u32 pltt;
    int v0;
    u8 nv;
    u8 front;
    u8 tvVp; /* hw_tv_scale it was projected at for the tv screen, 0 for the DS screen */
    s16 ymin, ymax;
} HwPoly;
#endif
#ifdef HW_GPU_EXTERNAL
#define HW_2D_REG_WORDS 28 /* an engine's registers 0x00-0x6F */
#define HW_2D_BANDS 16     /* most bands per engine; further lines join the last */
typedef struct HwBand {
    int y0, y1;                /* DS lines y0 to y1 - 1 */
    u32 reg[HW_2D_REG_WORDS];  /* as on line y0 */
    s32 refX[2], refY[2];      /* BG2/BG3 internal reference points on line y0 (20.8) */
} HwBand;
typedef struct Hw2dFrame {
    int nband[2];
    HwBand band[2][HW_2D_BANDS];
    u32 powcnt1;
    u32 tv; /* gpu3d_tv_shown at line 0 */
    u8 palette[0x800];
    u8 oam[0x800];
} Hw2dFrame;

typedef struct Hw3dList {
    const HwPoly *poly;
    const HwVtx *vtx;
    /* The backend may keep vtx, to draw from or write to, if it sets spare to another array of
     * GPU3D_VTX_MAX vertices for the geometry engine to use instead. If spare stays NULL, vtx
     * belongs to the engine again after the call. */
    HwVtx *spare;
    int npoly, nvtx;
    u32 tv;         /* HW_TV_* bits: projected for the tv screen */
    u32 swapParam;  /* SWAP_BUFFERS: bit 0 manual translucent sort, bit 1 w-buffer */
    int slot;       /* the layer for dual 3D, else 0; the backend may keep each slot's list */
    BOOL kept;      /* the slot's list has not changed; poly and vtx are NULL */
    float wmin, wmax; /* range of clip w in the list; equal if orthographic */
    /* A vertex of depth class k has depth depA[k] + depB[k] / w. If depB is 0, w is the same for
     * the whole class (an orthographic projection) and the vertex's own depth counts. */
    int ncls;
    float depA[HW_DEPTH_CLASSES], depB[HW_DEPTH_CLASSES];
} Hw3dList;
typedef struct Hw3dFrame {
    int nlist;          /* 1, or 2 for dual 3D (list 1 over list 0 with its own depth) */
    Hw3dList list[2];
    u32 disp3dcnt;
    const u32 *rregs;   /* 0x04000320-0x040003BF */
    int scale;          /* hw_tv_scale the tv lists were projected at */
} Hw3dFrame;

/* *f stays valid and unchanged until the next call, so the backend can read it in place. */
void hw_ext_frame2d(const Hw2dFrame *f);
void hw_ext_render3d(Hw3dFrame *f); /* writes Hw3dList.spare only */
/* The game allocated a block of texture memory (pltt 0) or palette memory, with this NNSGfd key
 * (TV_PORT_VRAM_TEX and TV_PORT_VRAM_PLTT, port/tv/vram.c). */
void hw_ext_vram_block(int pltt, u32 key);
BOOL hw_ext_render3d_again(void); /* TRUE: textures were missing, so render the list again later */
#endif

/* Which 512-byte pages of hw_vram were written since the renderer last looked (set by the bus and
 * by display capture), and how often all of VRAM was replaced by a reset or a state load. VRAMCNT
 * changes are not included; a renderer has to check where each texture's range is mapped. */
#define HW_VRAM_PAGE_SHIFT 9
#define HW_VRAM_PAGES (VRAM_TOTAL >> HW_VRAM_PAGE_SHIFT)
extern u8 hw_vram_dirty[HW_VRAM_PAGES];
extern u32 hw_vram_map_gen;

/* ---- Hardware renderers (rh_pc --renderer, port/sdl2) ----
 * Chosen at run time, unlike HW_GPU_EXTERNAL. At line 214 the 3D engine hands each list to the
 * backend (render3d). The 2D engines draw their layers and leave a record for each pixel
 * (HW_REC_*, below) that says how to blend it with the 3D. read3d gets the picture back at 1x
 * for display captures, save states and the switch to software; load3d goes the other way.
 * hw_accel is NULL for the software renderer. */
#ifndef HW_GPU_EXTERNAL
typedef struct HwAccelList {
    const HwPoly *poly;
    const HwVtx *vtx;
    /* x and y of each vertex with their fraction, in the same pixels as vtx. NULL if there are
     * only whole pixels, as in a list made before the renderer was switched on. */
    const float *sub;
    int npoly, nvtx;
    u32 swapParam; /* SWAP_BUFFERS: bit 0 manual translucent sort, bit 1 w-buffer */
    BOOL keepColor; /* dual 3D: drawn over the previous list's colors, with its own depth */
    /* hw_motion, for render3d_ip: x and y of each vertex in the picture before, in the same
     * pixels as sub. New polygons have their current place. NULL if not known. cut: nothing in
     * that picture matches this one (another scene, a camera cut). */
    const float *prev;
    BOOL cut;
} HwAccelList;
typedef struct HwAccel3d {
    int nlist; /* 1, or 2 for dual 3D */
    HwAccelList list[2];
    u32 tv;    /* HW_TV_* bits: a tv frame (HW_TV_FRAME_W(tv) x HW_TV_H), or 0 for a DS frame */
    int w, h;  /* the frame in DS or tv pixels */
    int scale; /* vertex pixels per frame pixel (hw_tv_scale for a tv list, else 1) */
    u32 disp3dcnt;
    const u32 *rregs; /* 0x04000320-0x040003BF */
    u32 serial; /* gpu3d_serial() of this frame */
} HwAccel3d;
typedef struct HwAccel {
    void (*render3d)(void *user, const HwAccel3d *f);
    /* frame `serial` at w x h: BGR555 color and alpha 0-31, in the software renderer's format */
    void (*read3d)(void *user, u32 serial, u16 *color, u8 *alpha, int w, int h);
    void (*load3d)(void *user, u32 serial, u32 tv, const u16 *color, const u8 *alpha, int w, int h);
    void *user;
    /* hw_interp: draws a frame in between, like render3d but into its own target. That target is
     * shown instead of render3d's until the next call; NULL goes back to render3d's. */
    void (*render3d_ip)(void *user, const HwAccel3d *f);
} HwAccel;
extern const HwAccel *hw_accel;
/* Switches the renderer between frames; NULL is software. The 3D picture shown is kept. */
void hw_accel_set(const HwAccel *a);
/* Number of 3D frames rendered or handed over so far, which identifies the frame shown. */
u32 gpu3d_serial(void);

/* A record is 4 u16 a pixel:
 *   [0] bits 0-14: the final color where the 3D is transparent. Bit 15 (HW_REC_HAS3D): the pixel
 *       depends on the 3D; otherwise [1] to [3] are 0.
 *   [1] the other color of the formula (BGR555, before master brightness)
 *   [2] bits 0-2: the formula (HW_REC_3D...), bits 3-7: weight a or EVY, bits 8-12: weight b,
 *       bit 13: bit 9 of the 3D layer's x
 *   [3] bits 0-1: master brightness mode (1 up, 2 down), bits 2-6: its factor, bits 7-15: the
 *       low 9 bits of the 3D layer's x, with BG0's scroll added
 * C is the 3D pixel's BGR555 color and A its alpha. If A is 0 the pixel is [0], else:
 *   HW_REC_3D        C
 *   HW_REC_BLEND3D   C over [1] by A, with the DS's weights (A+1)/32 and (31-A)/32
 *   HW_REC_BRIGHTEN  C brightened by a
 *   HW_REC_DARKEN    C darkened by a
 *   HW_REC_UNDER     [1] blended over C, weights a/16 and b/16
 *   HW_REC_CONST     [1]
 * Master brightness comes last. */
#define HW_REC_WORDS 4
#define HW_REC_HAS3D 0x8000
#define HW_REC_3D 0
#define HW_REC_BLEND3D 1
#define HW_REC_BRIGHTEN 2
#define HW_REC_DARKEN 3
#define HW_REC_UNDER 4
#define HW_REC_CONST 5
/* The DS screens of the last frame (0 = top, 1 = bottom): 256x192 records */
const u16 *gpu2d_records(int screen);
/* The tv screen of the last frame (gpu2d_tv_width() x HW_TV_H records, at scale 1), or NULL */
const u16 *gpu2d_tv_records(void);
/* gpu3d_serial() of the 3D frame that those records go with */
u32 gpu2d_records_3d(void);
#endif

/* ---- ARM7 devices ---- */

/* Sound (hw/sound.c): ARM7 0x04000400-0x0400051F (channels, SOUNDCNT, SOUNDBIAS, capture). */
void sound_reset(void);
u32 sound_read32(u32 addr);
void sound_write32(u32 addr, u32 val, u32 mask);
/* Runs the mixer up to hw_now() and adds the samples to the output ring. */
void sound_run(void);
/* TRUE while sound_run may be called less often, because no capture unit is writing the mix into
 * memory that the game can read. */
BOOL sound_can_wait(void);
/* Takes samples from the output ring as interleaved stereo s16 at `rate` Hz, or at the mixer's
 * own 32728.5 Hz if rate is 0. Returns the number of frames written. */
int sound_pull(s16 *out, int frames, int rate);
/* Frames waiting in the output ring, and samples of silence padded so far. */
void sound_stats(int *buffered, u32 *underflows);
/* Volumes of the music and the sound effects, 0 to 100. At 100 the mix is the game's. Music is
 * the PCM16 streams on channels 4 to 7 (sound.c). */
void sound_set_gains(int musicPercent, int sfxPercent);
/* RH_MIXCAP (sound.c): a frame starts. `word` is kept with it. */
void sound_mixcap_frame(long frame, u32 word);

/* SPI bus (hw/spi.c): ARM7 0x040001C0 SPICNT, 0x040001C2 SPIDATA. The devices are power
 * management, firmware flash (built-in user settings) and the touch screen (TSC2046). */
void spi_reset(void);
u32 spi_read32(u32 addr);
void spi_write32(u32 addr, u32 val, u32 mask);
/* User settings block the boot code copies to 0x027FFC80 (0x70 bytes). */
void spi_firmware_user_settings(u8 out[0x70]);

/* RTC (hw/rtc.c): ARM7 0x04000138 serial port. Reads the host clock. */
void rtc_reset(void);
u32 rtc_read32(u32 addr);
void rtc_write32(u32 addr, u32 val, u32 mask);

/* Cartridge backup memory (hw/backup.c), behind AUXSPICNT 0x040001A0 and AUXSPIDATA 0x040001A2,
 * which the card module handles. Saves to a host file. */
#define BACKUP_EEPROM_8K 1   /* 2 address bytes */
#define BACKUP_EEPROM_64K 2  /* 2 address bytes */
#define BACKUP_EEPROM_128K 3 /* 3 address bytes */
#define BACKUP_FLASH_256K 4
#define BACKUP_FLASH_512K 5
#define BACKUP_FLASH_1M 6
void backup_reset(const char *savePath, int type);
u8 backup_spi_transfer(u8 val, BOOL hold); /* one byte; hold = chip select stays low after it */
void backup_spi_deselect(void);
void backup_flush(void);

#endif /* PORT_HW_H */
