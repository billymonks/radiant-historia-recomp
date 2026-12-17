/* Runs both CPUs in short slices against one clock (ARM7 cycles), steps the display line by line
 * and hands finished frames to the frontend. */
#include <stdio.h>
#include <stdlib.h>

#include "rt_internal.h"
#include "state.h"

RT_HOTDATA static u64 g_now;
HwInput hw_input;

u64 hw_now(void) { return g_now; }

/* instructions per ARM7 cycle */
#define ARM9_IPC 2
#define ARM7_IPC 1
/* Cycles each CPU runs before the other gets a turn. A shorter slice keeps the two closer
 * together but switches fibers more often. */
#ifdef RT_SLICE
#define SLICE RT_SLICE
#else
#define SLICE 128
#endif

#include "port/platform.h"
u64 g_prof[4]; /* ns: cpu9, cpu7, 2d, 3d */
/* RH_PROF: times the CPUs and engines. Off by default, because a slice is only 128 cycles
 * and the clock is read several times in each. */
int g_profOn;


/* RH_EPISODES=FILE: at exit, each CPU's instructions by episode kind. An episode runs from
 * the interrupt that wakes a halted CPU to its next halt; its kind is the interrupts pending
 * at the wake, the devices it touched, and whether the frame was even or odd. */
#ifdef RT_COUNTERS
#include <stdio.h>
extern u32 io_irq_cause(int cpu);
extern u32 rt_ep_dev[2];
extern long g_gpu3dVblanks;
#define EP_SLOTS 1024
static struct { u32 key, cause, dev, n; u64 instr; } g_ep[EP_SLOTS];
static const char *g_epPath;
static int g_epInit;
static long g_epFirst = -1;
static struct { int on; u32 cause, par; u64 instr; } g_epCur[2];

static void ep_write(void)
{
    FILE *f = fopen(g_epPath, "w");
    int i;
    if (!f) return;
    fprintf(f, "frames %ld\n", g_gpu3dVblanks - g_epFirst);
    for (i = 0; i < EP_SLOTS; i++)
        if (g_ep[i].n)
            fprintf(f, "ep %u %u %08X %03X %u %llu\n", g_ep[i].key >> 31, (g_ep[i].key >> 30) & 1, g_ep[i].cause,
                    g_ep[i].dev, g_ep[i].n, (unsigned long long)g_ep[i].instr);
    fclose(f);
}

static void ep_end(int cpu)
{
    u32 cause = g_epCur[cpu].cause, dev = rt_ep_dev[cpu];
    u32 key = ((u32)cpu << 31) | (g_epCur[cpu].par << 30) | ((cause * 2654435761u + dev * 40503u) & 0x3FFFFFFF);
    u32 h = (key * 2654435761u) >> 22;
    while (g_ep[h].n && (g_ep[h].key != key || g_ep[h].cause != cause || g_ep[h].dev != dev)) h = (h + 1) & (EP_SLOTS - 1);
    g_ep[h].key = key;
    g_ep[h].cause = cause;
    g_ep[h].dev = dev;
    g_ep[h].n++;
    g_ep[h].instr += g_epCur[cpu].instr;
    g_epCur[cpu].on = 0;
}
#endif

RT_HOT static void run_cpu(Cpu *c, u64 cycles, int ipc)
{
    u64 t0;
#ifdef RT_COUNTERS
    if (!g_epInit) {
        g_epInit = 1;
        g_epPath = getenv("RH_EPISODES");
        if (g_epPath) atexit(ep_write);
    }
#endif
    if (c->halted && !io_irq_wake(c->id)) {
        c->budget = 0;
        return;
    }
#ifdef RT_COUNTERS
    if (g_epPath && !g_epCur[c->id].on) {
        if (g_epFirst < 0) g_epFirst = g_gpu3dVblanks;
        g_epCur[c->id].on = 1;
        g_epCur[c->id].cause = c->halted ? io_irq_cause(c->id) : 0;
        g_epCur[c->id].par = (u32)(g_gpu3dVblanks & 1);
        g_epCur[c->id].instr = 0;
        rt_ep_dev[c->id] = 0;
    }
#endif
    c->budget += (s32)(cycles * ipc);
    if (c->budget > 0) {
        s32 before = c->budget;
        if (g_profOn) {
            t0 = Platform_TicksNs();
            rt_run(c);
            g_prof[c->id] += Platform_TicksNs() - t0;
        } else {
            rt_run(c);
        }
        c->instrs += (u64)(before - c->budget);
#ifdef RT_COUNTERS
        if (g_epPath) {
            g_epCur[c->id].instr += (u64)(before - c->budget);
            if (c->halted) ep_end(c->id);
        }
#endif
    }
}

/* io_timers_next (io.c) without the call while its cached answer is valid. */
extern u64 g_timerNext;
extern BOOL g_timerNextOk;
static inline u64 timers_next(void)
{
    if (!g_timerNextOk) return io_timers_next();
    return g_timerNext < g_now ? g_now : g_timerNext;
}

#ifndef SOUND_LINES
#define SOUND_LINES 32 /* a power of two */
#endif

u32 g_schedSlices; /* turns of the two CPUs, for the Dreamcast readout */
u64 hud_instrs(int cpu) { return cpu ? rt_cpu7.instrs : rt_cpu9.instrs; }

RT_HOT static void run_until(u64 t)
{
    while (g_now < t) {
        g_schedSlices++;
        u64 step = t - g_now, tn;
        if (step > SLICE) step = SLICE;
        tn = timers_next();
        if (tn > g_now && tn - g_now < step) step = tn - g_now;
        if (step == 0) step = 1;
        run_cpu(&rt_cpu9, step, ARM9_IPC);
        run_cpu(&rt_cpu7, step, ARM7_IPC);
        g_now += step;
        /* Advance the timers only when one is due. Asked again here because the slice may
         * have set one. */
        if (timers_next() <= g_now) io_timers_advance();
    }
}

/* Like run_until, but while both CPUs are halted, time jumps to the next timer due or to t. Only
 * a timer or a line's events can wake them, so the result is the same. */
static void run_to(u64 t)
{
    while (g_now < t && rt_cpu9.halted && rt_cpu7.halted && !io_irq_wake(HW_ARM9) && !io_irq_wake(HW_ARM7)) {
        u64 tn = timers_next();
        if (tn <= g_now) break; /* a timer is due now: leave it to a slice */
        g_now = tn < t ? tn : t;
        rt_cpu9.budget = rt_cpu7.budget = 0; /* what run_cpu leaves for a halted CPU */
        if (timers_next() <= g_now) io_timers_advance();
    }
    if (g_now < t) run_until(t);
}

/*
 * The governor (RT_GOVERNOR, Dreamcast only; docs/dreamcast.md, "Time").
 *
 * When the DS's ARM9 has too much to do, the picture is late but the sound keeps going. To get the
 * same here, the ARM9 gets no instructions in a line if the rest of the frame's work would end too
 * late. The game just sees a slower ARM9.
 *
 * - The slack is 25 ms, so a long frame can run into the short one after it.
 * - The ARM9 always gets GOV_FLOOR_NS per frame, because it also fills the music's buffers.
 * - RH_GOV=0 turns it off; RH_GOV=N sets the slack in milliseconds.
 */
#ifdef RT_GOVERNOR
#include "port/port.h"
#define GOV_FLOOR_NS 3000000ull
#define GOV_MARGIN_NS 500000ull
BOOL io_card_spinning(void); /* io.c: the ARM9 is only waiting for a block of the disc */
/* Set by main.c from the reset chord until the game's next tv screen. The reset reloads
 * both binaries from the card with the ARM9 while the ARM7 spins. Holding the ARM9 then
 * would stretch the reload to minutes, and no sound is playing that would need it. */
extern int rt_reset_reload;
u32 g_govHeld;   /* lines the ARM9 was held in, for the readout */
static int g_gov = -1;
static u64 g_govSlack, g_govRest = 4000000ull;
static u64 g_govEntry, g_govUsed, g_govSpan, g_govPace;
static BOOL g_govOpen, g_govNow;
static int g_govMask; /* the clock is read on lines where line & mask is 0 (RH_GOVMASK); 0 means every line */
extern u64 g_portPaceNs;

/* A frame starts. The time the last frame spent outside the ARM9's lines becomes the
 * estimate for this one. A larger value is taken at once and decays slowly, since a picture
 * is only handed over every other frame. */
static void gov_frame(u64 now)
{
    if (g_gov < 0) {
        const char *e = getenv("RH_GOV");
        g_gov = !e || atoi(e) != 0;
        g_govSlack = e && atoi(e) > 0 ? (u64)atoi(e) * 1000000ull : 25000000ull;
        if (getenv("RH_GOVMASK")) g_govMask = atoi(getenv("RH_GOVMASK"));
    }
    if (g_govEntry) {
        u64 total = now - g_govEntry, out = g_govUsed + (g_portPaceNs - g_govPace);
        u64 rest = total > out ? total - out : 0;
        if (rest > 12000000ull) rest = 12000000ull; /* a disc read or a debugger: not representative */
        g_govRest = rest > g_govRest ? rest : g_govRest - (g_govRest - rest) / 8;
    }
    g_govEntry = now;
    g_govPace = g_portPaceNs;
    g_govUsed = 0;
    g_govOpen = FALSE;
}

/*
 * The music. CRI ADX's server (0x02109040 once a frame, 0x02108FFC in long loops) decodes the music
 * on the ARM9. If it runs too late the music drops out for 1,536 samples (47 ms). So while music
 * plays and the server last ran more than GOV_SERVE_CYCLES ago, the ARM9 is not held until it has
 * run again.
 *
 * 0x021624FC has the OS_GetTick of the server's last run. 0x021624F8 points to the sound state,
 * whose channel flags at +0x18 have bit 0 set while playing.
 */
#define GOV_SERVE_CYCLES ((u64)HW_CLOCK_HZ * 40 / 1000) /* 40 ms of the DS's time */
static u32 g_govServeTick;
static u64 g_govServeAt;
u32 g_govServeGapMax; /* longest gap between two runs, in DS cycles, in the readout's window */
u32 g_govServeGapEver; /* the same since the readout was last reset */

/* Checked at every line. TRUE when music plays and its server is overdue. */
static BOOL gov_music_due(void)
{
    u32 state = RT_LD32(hw_main_ram + 0x1624F8), tick = RT_LD32(hw_main_ram + 0x1624FC);
    BOOL playing;
    if (state - 0x02000000u >= HW_MAIN_RAM_SIZE - 0x20) {
        playing = FALSE;
    } else {
        const u8 *flags = hw_main_ram + (state - 0x02000000u) + 0x18;
        playing = ((flags[0] | flags[1]) & 1) != 0;
    }
    if (tick != g_govServeTick) {
        u64 gap = g_now - g_govServeAt;
        /* only gaps while the music plays count */
        if (playing && g_govServeAt && gap > g_govServeGapMax && gap < HW_CLOCK_HZ) g_govServeGapMax = (u32)gap;
        if (playing && g_govServeAt && gap > g_govServeGapEver && gap < HW_CLOCK_HZ) g_govServeGapEver = (u32)gap;
        {
            /* RH_WAITLOG=1 prints every gap over 30 ms */
            static int log = -1;
            if (log < 0) log = getenv("RH_WAITLOG") ? 1 : 0;
            if (log && playing && g_govServeAt && gap > HW_CLOCK_HZ / 33 && gap < HW_CLOCK_HZ)
                printf("[rhdc] sgap %u us at %u ms\n", (unsigned)(gap * 1000000ull / HW_CLOCK_HZ),
                       (unsigned)(g_now * 1000ull / HW_CLOCK_HZ));
        }
        g_govServeTick = tick;
        g_govServeAt = g_now;
        return FALSE;
    }
    return playing && g_now - g_govServeAt > GOV_SERVE_CYCLES;
}

/* A line starts: TRUE if the ARM9 is held in it. */
static BOOL gov_line(void)
{
    u64 now;
    BOOL music = gov_music_due();
    if (rt_cpu9.halted && !io_irq_wake(HW_ARM9)) {
        if (g_govOpen) { /* its work ended in the line before */
            g_govUsed += Platform_TicksNs() - g_govSpan;
            g_govOpen = FALSE;
        }
        return FALSE;
    }
    now = Platform_TicksNs();
    if (g_govOpen) g_govUsed += now - g_govSpan;
    if (g_govUsed >= GOV_FLOOR_NS && now + g_govRest + GOV_MARGIN_NS > Port_FrameDueNs() + g_govSlack &&
        !music) {
        g_govOpen = FALSE;
        return TRUE;
    }
    g_govSpan = now;
    g_govOpen = TRUE;
    return FALSE;
}
#endif

void sched_init(void)
{
    g_now = 0;
    if (getenv("RH_PROF")) g_profOn = 1; /* the Dreamcast readout may have set it already */
}

/* Runs one frame, lines 0 to 262. The caller presents it. */
u64 g_frameStartNs; /* host time when the current frame started, for the watchdogs */
void rt_audio_topup(void); /* main.c */

#define RENDER_LINES 22
static int sRenderWait = -1; /* lines the ARM9 must still run before the 3D is rendered, -1 for none */

BOOL sched_frame(void)
{
    int line;
    g_frameStartNs = Platform_TicksNs();
#ifdef RT_GOVERNOR
    gov_frame(g_frameStartNs);
#endif
    for (line = 0; line < HW_LINES_PER_FRAME; line++) {
        u64 base = g_now;
        BOOL held = FALSE;
        io_line_start(line);
#ifndef RT_GOVERNOR
        {
            /* RH_HOLDTEST=N, on the PC: the ARM9 runs only in the N lines from the
             * V-blank's start, as it does under the Dreamcast's governor when the console
             * is far behind. */
            static int test = -1;
            if (test < 0) test = getenv("RH_HOLDTEST") ? atoi(getenv("RH_HOLDTEST")) : 0;
            if (test && (line + HW_LINES_PER_FRAME - 192) % HW_LINES_PER_FRAME >= test) {
                held = TRUE;
                rt_cpu9.budget -= (s32)(HW_CYCLES_PER_LINE * ARM9_IPC);
            }
        }
#endif
#ifdef RT_GOVERNOR
        /* When held, the line's instructions are taken from the budget before run_cpu adds
         * them. */
        if (g_gov && !(line & g_govMask)) g_govNow = gov_line() && !rt_reset_reload;
        if ((g_gov && g_govNow) || io_card_spinning()) {
            held = TRUE;
            g_govHeld++;
            rt_cpu9.budget -= (s32)(HW_CYCLES_PER_LINE * ARM9_IPC);
        }
#endif
        if (line == 0) gpu2d_frame_start();
        if (line == 192) {
            u64 t0 = g_profOn ? Platform_TicksNs() : 0;
            gpu2d_vblank();
            if (gpu3d_vblank() || sRenderWait < 0) sRenderWait = RENDER_LINES;
            if (g_profOn) g_prof[3] += Platform_TicksNs() - t0;
        }
        /* The DS renders the 3D RENDER_LINES after the V-blank that took its swap, and the game
         * uploads the textures in between. Only count lines where the ARM9 is not held, or the
         * 3D would use textures that are not written yet. */
        if (sRenderWait == 0) {
            u64 t0 = g_profOn ? Platform_TicksNs() : 0;
            sRenderWait = -1;
            gpu3d_render();
            if (g_profOn) g_prof[3] += Platform_TicksNs() - t0;
        } else if (sRenderWait > 0 && !held) {
            sRenderWait--;
        }
        /* With both CPUs halted, all lines up to the next event (io_line_event, the 3D's
         * line, the mixer's turn, a timer) pass in one step. No code runs in them, so only
         * the per-line work of the 2D engines has to be done. */
        if ((held || (rt_cpu9.halted && !io_irq_wake(HW_ARM9))) && rt_cpu7.halted && !io_irq_wake(HW_ARM7) &&
            sound_can_wait()) {
            u64 tn = timers_next();
            int end = io_line_event(line);
            /* stop at the line the 3D is rendered in */
            if (sRenderWait == 0 || (sRenderWait > 0 && !held)) {
                if (end > line + 1 + sRenderWait) end = line + 1 + sRenderWait;
            }
            if (end > (line | (SOUND_LINES - 1)) + 1) end = (line | (SOUND_LINES - 1)) + 1;
            if (tn < base + (u64)(end - line) * HW_CYCLES_PER_LINE) end = line + (int)((tn - base) / HW_CYCLES_PER_LINE);
            if (end > line + 1) {
                if (sRenderWait > 0 && !held) sRenderWait -= end - line - 1;
                if (line < 192) gpu2d_render_lines(line, end < 192 ? end : 192);
                g_now = base + (u64)(end - line) * HW_CYCLES_PER_LINE;
                line = end - 1;
                io_lines_skipped(line);
                rt_cpu9.budget = rt_cpu7.budget = 0;
                if (timers_next() <= g_now) io_timers_advance();
                if ((line & (SOUND_LINES - 1)) == SOUND_LINES - 1 || line == HW_LINES_PER_FRAME - 1) {
                    sound_run();
                    rt_audio_topup();
                }
                continue;
            }
        }
        run_to(base + 1536);
        if (line < 192) {
            u64 t0 = g_profOn ? Platform_TicksNs() : 0;
            gpu2d_render_line(line);
            if (g_profOn) g_prof[2] += Platform_TicksNs() - t0;
        }
        io_hblank(line);
        run_to(base + HW_CYCLES_PER_LINE);
        /* Run the mixer every SOUND_LINES lines; it is faster in larger pieces. The output is
         * the same, because it is also brought up to date before every access to a sound
         * register (io.c) and before every interrupt (rt_irq). */
        if ((line & (SOUND_LINES - 1)) == SOUND_LINES - 1 || line == HW_LINES_PER_FRAME - 1 || !sound_can_wait()) {
            sound_run();
            rt_audio_topup(); /* main.c: refills the host's audio queue */
        }
    }
#ifdef RT_IOSTAT
    {
        extern void io_stat_frame(void);
        io_stat_frame();
    }
#endif
    return TRUE;
}

void sched_state(HwState *s)
{
    hw_state_section(s, "sched");
    HW_STATE_VAL(s, g_now);
    HW_STATE_VAL(s, hw_input.keys);
    HW_STATE_VAL(s, hw_input.penDown);
    HW_STATE_VAL(s, hw_input.penX);
    HW_STATE_VAL(s, hw_input.penY);
    HW_STATE_VAL(s, hw_input.lidClosed);
    if (s->loading) g_frameStartNs = Platform_TicksNs();
}
