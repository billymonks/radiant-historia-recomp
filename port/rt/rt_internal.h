#ifndef PORT_RT_INTERNAL_H
#define PORT_RT_INTERNAL_H

#include "rt.h"
#include "state.h"

/* cpu.c */
u32 rt_rd32(Cpu *c, u32 a);
u32 rt_rd16(Cpu *c, u32 a);
u32 rt_rd8(Cpu *c, u32 a);
void rt_wr32(Cpu *c, u32 a, u32 v);
void rt_wr16(Cpu *c, u32 a, u32 v);
void rt_wr8(Cpu *c, u32 a, u32 v);
void rt_init_cpu_fibers(void);
void rt_trace_init(void);
void rt_yield(Cpu *c);
void rt_run(Cpu *c);
u32 rt_irq(Cpu *c, u32 resumePc);
const char *rt_func_name(Cpu *c, u32 addr);
void rt_host_frame(Cpu *c, int delta); /* a host frame holding guest state starts (+1) or ends (-1) */
BOOL rt_state_ready(const char **why);
void cpu_state(HwState *s);

/* interp.c */
u32 rt_interpret(Cpu *c, u32 entry);
u32 rt_interpret_mode(Cpu *c, u32 entry, int mode);
u32 rt_call_any(Cpu *c, u32 addr);

/* hle.c */
RtFn rt_hle_find(Cpu *c, u32 addr);

/* tv.c: the tv layer's memory and port block (tv_port.h) */
extern u8 rt_tv_mem[]; /* RT_TV_MEM_SIZE bytes from TV_MODULE_BASE */
extern const u32 rt_tv_mem_size;
extern u8 rt_tv_port[];
void rt_tv_reset(void);
void tv_layer_reset(void); /* port/tv: clears the layer's own variables, at boot and after loading a state */
void rt_tv_port_write(u32 off, u32 val, u32 mask); /* guest write to the port block */
void rt_tv_set_stick(int x, int y); /* TV_PORT_STICK */
void rt_tv_set_to_title(void); /* TV_PORT_TO_TITLE */
#ifndef HW_GPU_EXTERNAL
void rt_tv_set_side(int side, int uiWide); /* TV_PORT_SIDE, TV_OPTION_UI_WIDE */
#endif

/* io.c */
void io_reset(void);
u32 io_read32(int cpu, u32 addr);
void io_write32(int cpu, u32 addr, u32 val, u32 mask);
u32 io9_math_read32(u32 addr); /* the ARM9's 0x04000280 to 0x040002BF, word aligned */
void io9_math_write32(u32 addr, u32 val, u32 mask);
void io_write16(int cpu, u32 addr, u32 val);
BOOL io_irq_pending(int cpu);
BOOL io_irq_wake(int cpu);
void io_set_ime(int cpu, u32 v);
void io_line_start(int line);
void io_hblank(int line);
int io_line_event(int line);
void io_lines_skipped(int last);
void io_timers_advance(void);
u64 io_timers_next(void);
void io_dma_trigger(int cpu, int mode);
void io_card_set_rom(const u8 *rom, u32 size);
BOOL io_card_range_ready(u32 addr, u32 len); /* TV_PORT_DISC: TRUE if reading this range would not wait */
u32 io_card_chip_id(void);
void io_state(HwState *s);

/* bus.c */
extern u8 rt_itcm[0x8000];
extern u8 rt_arm7_wram[0x10000];
void bus_reset(void);
void bus_state(HwState *s);

/* sched.c */
void sched_init(void);
BOOL sched_frame(void); /* runs one frame; FALSE when the user quit */
void sched_state(HwState *s);

/* savestate.c: whole-machine snapshots between frames (docs/pc_runtime.md) */
BOOL savestate_save(const char *path, long frame, char *err, size_t errSize);
BOOL savestate_load(const char *path, long *frame, char *err, size_t errSize);

/* boot.c */
BOOL boot_load_rom(const char *path);
/* Reads the cartridge image (0xFF past its end), from memory or through RT_ROM_STREAM's cache. */
void boot_rom_read(void *dst, u32 off, u32 len);
void boot_direct(void);

/* xbox_buttons.c (PORT_XBOX_BUTTONS): swaps the game's X and Y labels in the cartridge
 * image. */
void xbox_buttons_build(void);
void xbox_buttons_apply(u8 *dst, u32 off, u32 len);
extern int rt_xbox_buttons; /* 0: labels left as they are (the PC's Nintendo layout) */

#endif
