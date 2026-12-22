/* I/O registers of both CPUs: interrupts, display status, timers, DMA, IPC, keypad, cartridge
 * and math. Video, 3D, sound, SPI, RTC and save memory are in port/hw. */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include "rt_internal.h"
#include "state.h"

typedef struct Timer {
    u16 reload, ctrl;
    u32 counter;
    u64 last;
} Timer;

typedef struct Dma {
    u32 sad, dad, cnt;
    u32 src, dst, count; /* working copies, latched when the channel is enabled */
} Dma;

typedef struct CpuIo {
    u32 ime, ie, ifl;
    u16 dispstat;
    Timer tm[4];
    Dma dma[4];
    u32 dmaFill[4];
    u16 ipcsync;
    u16 fifocnt;
    u32 fifoLast; /* last word received; reading an empty FIFO returns it */
    u16 keycnt;
    u16 exmemcnt;
    u8 postflg;
    u16 powcnt2;
    u32 misc[0x400]; /* plain storage for unhandled registers, 0x04000000-0x04000FFF */
} CpuIo;

static CpuIo g_io[2];

/* IPC FIFOs: q[0] = ARM9 -> ARM7, q[1] = ARM7 -> ARM9 */
typedef struct Fifo {
    u32 d[16];
    int head, n;
} Fifo;
static Fifo g_fifo[2];

/* math unit (ARM9) */
static u16 g_divcnt, g_sqrtcnt;
/* An operand of the divider or the square root was written. The result is computed when it is
 * read. */
static BOOL g_divDirty, g_sqrtDirty;
static s64 g_divnum, g_divden, g_divres, g_divrem;
static u64 g_sqrtparam;
static u32 g_sqrtres;

/* cartridge */
static const u8 *g_rom;
static u32 g_romSize;
static u8 g_cardCmd[8];
static u32 g_romctrl;
static u16 g_auxspicnt;
static u8 g_auxspidata;
static u32 g_cardPos, g_cardLen, g_cardAddr, g_cardMode;
static u32 g_cardChipId = 0x00007FC2;
#ifdef RT_ROM_TRIMMED
static u32 g_cardMask; /* the chip's address mask (io_card_set_rom) */
#endif

static u16 g_vcount;

/* ------------------------------------------------------------------ interrupts */

RT_HOTP void hw_irq_raise(int cpu, int bit) { g_io[cpu].ifl |= 1u << bit; }
BOOL io_irq_pending(int cpu) { return (g_io[cpu].ime & 1) && (g_io[cpu].ie & g_io[cpu].ifl); }
BOOL io_irq_wake(int cpu) { return (g_io[cpu].ie & g_io[cpu].ifl) != 0; }
u32 io_irq_cause(int cpu) { return g_io[cpu].ie & g_io[cpu].ifl; }

#ifdef RT_COUNTERS
u32 rt_ep_dev[2]; /* RH_EPISODES (sched.c): bits for the devices a CPU touched since it woke */
static void ep_dev(int cpu, u32 a)
{
    u32 o = a & 0xFFFFFF, b = 0;
    if (a >= 0x04800000) b = 0x100;
    else if (a >= 0x04100000 || (o >= 0x180 && o < 0x190)) b = 8;
    else if (o >= 0x400 && o < 0x520 && cpu == HW_ARM7) b = 1;
    else if (o == 0x1C0 || o == 0x1C4) b = 2;
    else if (o == 0x138) b = 4;
    else if (o >= 0x320 && o < 0x6A4 && cpu == HW_ARM9) b = 0x20;
    else if (o >= 0x1A0 && o < 0x1C0) b = 0x40;
    else if (o >= 0xB0 && o < 0xE0) b = 0x80;
    rt_ep_dev[cpu] |= b;
}
#endif
void io_set_ime(int cpu, u32 v) { g_io[cpu].ime = v; }

/* ------------------------------------------------------------------ timers */

static const int k_prescale[4] = {0, 6, 8, 10};

static void timer_overflow(int cpu, int i, u32 n);

static void bus_w32(int cpu, u32 a, u32 v)
{
    if (cpu == HW_ARM9) bus9_wr32(a & ~3u, v); else bus7_wr32(a & ~3u, v);
}

/* Time of the next timer interrupt, valid while g_timerNextOk. It only changes on an overflow,
 * a timer write or a state load, because the overflow time of a running timer (last + ticks
 * left, scaled) is constant while it counts. sched.c reads both directly. */
u64 g_timerNext;
BOOL g_timerNextOk;

static void timer_tick(int cpu, int i, u32 ticks)
{
    Timer *t = &g_io[cpu].tm[i];
    u32 period, n;
    t->counter += ticks;
    if (t->counter < 0x10000) return;
    /* there may be several overflows (n), with a reload after each */
    period = 0x10000u - t->reload;
    n = (t->counter - 0x10000) / period + 1;
    t->counter -= n * period;
    g_timerNextOk = FALSE;
    timer_overflow(cpu, i, n);
}

static void timer_overflow(int cpu, int i, u32 n)
{
    Timer *t = &g_io[cpu].tm[i];
    if (t->ctrl & 0x40) hw_irq_raise(cpu, IRQ_TIMER0 + i);
    if (i < 3) {
        Timer *nx = &g_io[cpu].tm[i + 1];
        if ((nx->ctrl & 0x80) && (nx->ctrl & 0x04)) timer_tick(cpu, i + 1, n);
    }
}

void io_timers_advance(void)
{
    u64 now = hw_now();
    int cpu, i;
    for (cpu = 0; cpu < 2; cpu++) {
        for (i = 0; i < 4; i++) {
            Timer *t = &g_io[cpu].tm[i];
            u64 ticks;
            int sh;
            if (!(t->ctrl & 0x80) || (i > 0 && (t->ctrl & 0x04))) { t->last = now; continue; }
            sh = k_prescale[t->ctrl & 3];
            ticks = (now - t->last) >> sh;
            if (ticks) {
                t->last += ticks << sh;
                while (ticks) { /* in pieces: the last visit may be minutes ago */
                    u32 c = ticks > 0x10000000u ? 0x10000000u : (u32)ticks;
                    timer_tick(cpu, i, c);
                    ticks -= c;
                }
            }
        }
    }
}

/* When a timer next raises an interrupt, directly or through the timers that count its
 * overflows. The scheduler brings the timers up to date then. Register reads and writes do it
 * themselves. */
u64 io_timers_next(void)
{
    u64 now = hw_now();
    if (!g_timerNextOk) {
        u64 best = ~0ull;
        int cpu, i;
        for (cpu = 0; cpu < 2; cpu++) {
            for (i = 0; i < 4; i++) {
                Timer *t = &g_io[cpu].tm[i];
                u64 left, when;
                BOOL irq = (t->ctrl & 0x40) != 0;
                int j;
                if (!(t->ctrl & 0x80) || (i > 0 && (t->ctrl & 0x04))) continue;
                for (j = i + 1; !irq && j < 4; j++) { /* or a timer cascaded from it has one */
                    u16 c = g_io[cpu].tm[j].ctrl;
                    if (!(c & 0x80) || !(c & 0x04)) break;
                    irq = (c & 0x40) != 0;
                }
                if (!irq) continue;
                left = 0x10000 - t->counter;
                when = t->last + (left << k_prescale[t->ctrl & 3]);
                if (when < best) best = when;
            }
        }
        g_timerNext = best;
        g_timerNextOk = TRUE;
    }
    return g_timerNext < now ? now : g_timerNext;
}

static u32 timer_read(int cpu, int i)
{
    Timer *t = &g_io[cpu].tm[i];
    io_timers_advance();
    return (u32)(t->counter & 0xFFFF) | ((u32)t->ctrl << 16);
}

static void timer_write(int cpu, int i, u32 v, u32 mask)
{
    Timer *t = &g_io[cpu].tm[i];
    io_timers_advance();
    g_timerNextOk = FALSE;
    if (mask & 0xFFFF) t->reload = (u16)((t->reload & ~mask) | (v & mask));
    if (mask & 0xFFFF0000u) {
        u16 nc = (u16)(v >> 16);
        if (!(t->ctrl & 0x80) && (nc & 0x80)) {
            t->counter = t->reload;
            t->last = hw_now();
        }
        t->ctrl = nc;
    }
}

/* ------------------------------------------------------------------ DMA */

static void dma_run(int cpu, int ch)
{
    Dma *d = &g_io[cpu].dma[ch];
    u32 cnt = d->cnt;
    BOOL w32 = (cnt >> 26) & 1;
    int unit = w32 ? 4 : 2;
    int dctl = (cnt >> 21) & 3, sctl = (cnt >> 23) & 3;
    u32 n = d->count, k;
    int mode = cpu == HW_ARM9 ? (cnt >> 27) & 7 : (cnt >> 28) & 3;
    {
        static int dmalog = -1;
        if (dmalog < 0) dmalog = getenv("RH_DMALOG") != NULL;
        if (dmalog && (d->dst >> 24) == 6)
            fprintf(stderr, "dma cpu%d ch%d t=%llu src=%08X dst=%08X count=%u cnt=%08X\n", cpu ? 7 : 9, ch,
                    (unsigned long long)hw_now(), d->src, d->dst, n, cnt);
    }
    if (cpu == HW_ARM9 && w32 && dctl == 2 && sctl == 0 && (d->dst & ~0x3Fu) == 0x04000400 &&
        (d->src >> 24) == 0x02 && (d->src & 0x3FFFFF) + n * 4 <= HW_MAIN_RAM_SIZE) {
        /* display lists from main RAM to GXFIFO go straight to the geometry engine */
        gpu3d_fifo_words((const u32 *)(hw_main_ram + (d->src & 0x3FFFFC)), n);
        d->src += n * 4;
        n = 0;
    }
    if (n >= 8 && sctl == 0 && (dctl == 0 || dctl == 3) && !((d->src | d->dst) & (u32)(unit - 1))) {
        /* Plain memory to plain memory, such as textures into VRAM, is copied in one go if the
         * two ranges do not overlap. If they did, the order of the units would matter. */
        u32 len = n * (u32)unit;
        const u8 *sp = bus_span(cpu, d->src, len, FALSE);
        if (sp) {
            u8 *dp = bus_span(cpu, d->dst, len, TRUE);
            if (dp && (dp + len <= sp || sp + len <= dp)) {
                memcpy(dp, sp, len);
                d->src += len;
                d->dst += len;
                n = 0;
            }
        }
    }
    for (k = 0; k < n; k++) {
        if (w32) bus_w32(cpu, d->dst, hw_read32(cpu, d->src & ~3u));
        else hw_write16(cpu, d->dst & ~1u, hw_read16(cpu, d->src & ~1u));
        if (sctl == 0) d->src += unit; else if (sctl == 1) d->src -= unit;
        if (dctl == 0 || dctl == 3) d->dst += unit; else if (dctl == 1) d->dst -= unit;
    }
    if ((cnt >> 30) & 1) hw_irq_raise(cpu, IRQ_DMA0 + ch);
    if (((cnt >> 25) & 1) && mode != 0) {
        /* repeat: reload count (and destination for mode 3) */
        u32 mask = cpu == HW_ARM9 ? 0x1FFFFF : (ch == 3 ? 0xFFFF : 0x3FFF);
        d->count = d->cnt & mask;
        if (!d->count) d->count = mask + 1;
        if (dctl == 3) d->dst = d->dad;
    } else {
        d->cnt &= ~0x80000000u;
    }
}

void io_dma_trigger(int cpu, int mode)
{
    int ch;
    for (ch = 0; ch < 4; ch++) {
        Dma *d = &g_io[cpu].dma[ch];
        int m = cpu == HW_ARM9 ? (d->cnt >> 27) & 7 : (d->cnt >> 28) & 3;
        if ((d->cnt & 0x80000000u) && m == mode) dma_run(cpu, ch);
    }
}

static void dma_write(int cpu, int ch, int reg, u32 v, u32 mask)
{
    Dma *d = &g_io[cpu].dma[ch];
    if (reg == 0) d->sad = (d->sad & ~mask) | (v & mask);
    else if (reg == 1) d->dad = (d->dad & ~mask) | (v & mask);
    else {
        u32 old = d->cnt;
        d->cnt = (d->cnt & ~mask) | (v & mask);
        if (!(old & 0x80000000u) && (d->cnt & 0x80000000u)) {
            u32 cmask = cpu == HW_ARM9 ? 0x1FFFFF : (ch == 3 ? 0xFFFF : 0x3FFF);
            int m = cpu == HW_ARM9 ? (d->cnt >> 27) & 7 : (d->cnt >> 28) & 3;
            d->src = d->sad;
            d->dst = d->dad;
            d->count = d->cnt & cmask;
            if (!d->count) d->count = cmask + 1;
            if (m == 0) dma_run(cpu, ch);
            else if (cpu == HW_ARM9 && m == 7) dma_run(cpu, ch); /* GXFIFO mode: never full here */
            else if (cpu == HW_ARM9 && m == 5 && g_cardLen > g_cardPos) io_dma_trigger(HW_ARM9, 5);
            else if (cpu == HW_ARM7 && m == 2 && g_cardLen > g_cardPos) io_dma_trigger(HW_ARM7, 2);
        }
    }
}

/* ------------------------------------------------------------------ IPC */

static void fifo_irqs(void)
{
    int cpu;
    for (cpu = 0; cpu < 2; cpu++) {
        Fifo *send = &g_fifo[cpu], *recv = &g_fifo[cpu ^ 1];
        u16 cnt = g_io[cpu].fifocnt;
        if (!(cnt & 0x8000)) continue;
        if ((cnt & 0x0004) && send->n == 0) hw_irq_raise(cpu, IRQ_IPC_SEND_EMPTY);
        if ((cnt & 0x0400) && recv->n > 0) hw_irq_raise(cpu, IRQ_IPC_RECV_NOT_EMPTY);
    }
}

static u32 fifocnt_read(int cpu)
{
    Fifo *send = &g_fifo[cpu], *recv = &g_fifo[cpu ^ 1];
    u32 v = g_io[cpu].fifocnt & 0xC404;
    if (send->n == 0) v |= 1;
    if (send->n == 16) v |= 2;
    if (recv->n == 0) v |= 0x100;
    if (recv->n == 16) v |= 0x200;
    return v;
}

static void fifo_send(int cpu, u32 v)
{
    Fifo *f = &g_fifo[cpu];
    BOOL wasEmpty = f->n == 0;
    if (!(g_io[cpu].fifocnt & 0x8000)) return;
    if (f->n == 16) { g_io[cpu].fifocnt |= 0x4000; return; }
    f->d[(f->head + f->n) & 15] = v;
    f->n++;
    if (wasEmpty && (g_io[cpu ^ 1].fifocnt & 0x8400) == 0x8400) hw_irq_raise(cpu ^ 1, IRQ_IPC_RECV_NOT_EMPTY);
}

static u32 fifo_recv(int cpu)
{
    Fifo *f = &g_fifo[cpu ^ 1];
    u32 v;
    if (!(g_io[cpu].fifocnt & 0x8000)) return g_io[cpu].fifoLast;
    if (f->n == 0) { g_io[cpu].fifocnt |= 0x4000; return g_io[cpu].fifoLast; }
    v = f->d[f->head];
    f->head = (f->head + 1) & 15;
    f->n--;
    g_io[cpu].fifoLast = v;
    if (f->n == 0 && (g_io[cpu ^ 1].fifocnt & 0x8004) == 0x8004) hw_irq_raise(cpu ^ 1, IRQ_IPC_SEND_EMPTY);
    return v;
}

/* ------------------------------------------------------------------ cartridge */

void io_card_set_rom(const u8 *rom, u32 size)
{
    g_rom = rom;
    g_romSize = size;
#ifdef RT_ROM_TRIMMED
    {   /* this image is cut to its data; the chip the card mirrors within is a power of two */
        u32 chip = 0x8000;
        while (chip < size && chip < 0x80000000u) chip <<= 1;
        g_cardMask = size ? (chip - 1) | 0xFFF : 0;
    }
#endif
}

u32 io_card_chip_id(void) { return g_cardChipId; }

static u32 card_rom_word(u32 addr)
{
#ifdef RT_ROM_STREAM
    u8 b[4];
    boot_rom_read(b, addr, 4);
    return b[0] | (b[1] << 8) | (b[2] << 16) | ((u32)b[3] << 24);
#else
    u32 v = 0;
    int i;
    for (i = 0; i < 4; i++) {
        u32 a = addr + i;
        v |= (u32)(a < g_romSize ? g_rom[a] : 0xFF) << (8 * i);
    }
    return v;
#endif
}

static void card_finish(void)
{
    g_romctrl &= ~0x80800000u;
    if (g_auxspicnt & 0x4000) {
        hw_irq_raise(HW_ARM9, IRQ_CARD_DONE);
        hw_irq_raise(HW_ARM7, IRQ_CARD_DONE);
    }
}

/*
 * Dreamcast (RT_ROM_STREAM): if a transfer's block is not in the cache, "data ready" stays clear
 * until the reader thread has it (boot_rom_ready). The game waits as for a slow card while the
 * sound and frames go on. card_poll sets the flag, at every line and when the game reads the
 * register. RH_CARDWAIT=0 reads the block on the game's thread instead, which stalls the frame.
 */
#if defined(RT_ROM_STREAM) && defined(_arch_dreamcast)
#define CARD_WAIT 1
BOOL boot_rom_ready(u32 off);
extern u32 boot_rom_misses;
static BOOL g_cardWait;
static BOOL g_cardSpin; /* the ARM9 has read the flag during the wait, so it is in a wait loop */
static int g_cardWaitOn = -1;
extern int rt_reset_reload; /* main.c */

/* RH_WAITLOG=1 prints each wait for a block and how long it took in DS time */
static int g_cardWaitLog = -1;
static u64 g_cardWaitAt;

/* Whether a read waits for a block that is not in the cache. It does not while a reset reloads
 * the game (main.c): the ARM7 spins then and frames run long, so the game's thread never sleeps
 * and the reader thread would not get to run. */
static BOOL card_waits(void)
{
    if (g_cardWaitOn < 0) {
        const char *e = getenv("RH_CARDWAIT");
        g_cardWaitOn = !e || atoi(e) != 0;
    }
    return g_cardWaitOn && !rt_reset_reload;
}

static void card_poll(void)
{
    if (!boot_rom_ready(g_cardAddr)) return;
    if (g_cardWaitLog > 0)
        printf("[rhdc] cwait %08X %u us\n", (unsigned)g_cardAddr,
               (unsigned)((hw_now() - g_cardWaitAt) * 1000000ull / HW_CLOCK_HZ));
    g_cardWait = FALSE;
    g_cardSpin = FALSE;
    g_romctrl |= 0x00800000;
    io_dma_trigger(HW_ARM9, 5);
    io_dma_trigger(HW_ARM7, 2);
}
#endif

/* TRUE while the ARM9 only waits for the disc. The scheduler then skips its lines as for a
 * halted CPU (sched_frame). If an interrupt is due the line is not skipped, and the wait only
 * counts again once the loop reads the card register after the handler (io_read32, 0x1A4). */
BOOL io_card_spinning(void)
{
#ifdef CARD_WAIT
    if (!g_cardWait || !g_cardSpin) return FALSE;
    if (io_irq_pending(HW_ARM9) && !(rt_cpu9.cpsr & 0x80)) {
        g_cardSpin = FALSE;
        return FALSE;
    }
    return TRUE;
#else
    return FALSE;
#endif
}

/* TV_PORT_DISC (port/tv/system.c): whether the image's bytes [addr, addr + len) can be read
 * without waiting. If not, the reader is asked for a missing block. Always TRUE where the card
 * does not wait (card_waits), and on the PC, which holds the whole image. */
BOOL io_card_range_ready(u32 addr, u32 len)
{
#ifdef CARD_WAIT
    BOOL boot_rom_range_ready(u32 off, u32 len);
    static BOOL waiting;
    static u64 since;
    static u32 who[9], whoAddr; /* RH_WAITLOG: thread id, then return addresses from its stack */
    BOOL ok;
    if (!len || !card_waits() || addr >= g_romSize) return TRUE;
    ok = boot_rom_range_ready(addr, len);
    if (!ok && !waiting) {
        /* counted with the card's own waits, for the readout */
        waiting = TRUE;
        since = hw_now();
        boot_rom_misses++;
        if (g_cardWaitLog < 0) g_cardWaitLog = getenv("RH_WAITLOG") ? 1 : 0;
        if (g_cardWaitLog > 0) {
            u32 sp = rt_cpu9.r[13], t, w, k = 1;
            /* the id (+0x6C) of the running thread, which the game points to through 0x0215CDEC */
            memcpy(&t, hw_main_ram + (0x0215CDECu & 0x3FFFFF), 4);
            memcpy(&t, hw_main_ram + (t & 0x3FFFFF), 4);
            memcpy(&who[0], hw_main_ram + ((t + 0x6C) & 0x3FFFFF), 4);
            for (; k < 9 && sp >= 0x02000000u && sp < 0x023FFFFCu; sp += 4) {
                memcpy(&w, hw_main_ram + (sp & 0x3FFFFF), 4);
                if (w >= 0x02000000u && w < 0x02160000u && w != who[k - 1]) who[k++] = w;
            }
            for (; k < 9; k++) who[k] = 0;
            whoAddr = addr;
        }
    } else if (ok && waiting) {
        waiting = FALSE;
        if (g_cardWaitLog < 0) g_cardWaitLog = getenv("RH_WAITLOG") ? 1 : 0;
        if (g_cardWaitLog > 0)
            printf("[rhdc] dwait %08X %u us thread %u: %08X %08X %08X %08X %08X %08X %08X %08X\n", (unsigned)whoAddr,
                   (unsigned)((hw_now() - since) * 1000000ull / HW_CLOCK_HZ), (unsigned)who[0], (unsigned)who[1],
                   (unsigned)who[2], (unsigned)who[3], (unsigned)who[4], (unsigned)who[5], (unsigned)who[6],
                   (unsigned)who[7], (unsigned)who[8]);
    }
    return ok;
#else
    (void)addr;
    (void)len;
    return TRUE;
#endif
}

static void card_start(void)
{
    static const u32 sizes[8] = {0, 0x200, 0x400, 0x800, 0x1000, 0x2000, 0x4000, 4};
    u32 bs = (g_romctrl >> 24) & 7;
    g_cardLen = sizes[bs];
    g_cardPos = 0;
    g_cardMode = g_cardCmd[0];
    if (g_cardMode == 0xB7) {
        g_cardAddr = ((u32)g_cardCmd[1] << 24) | ((u32)g_cardCmd[2] << 16) | ((u32)g_cardCmd[3] << 8) | g_cardCmd[4];
#ifdef RT_ROM_TRIMMED
        if (g_cardMask) g_cardAddr &= g_cardMask;
#else
        if (g_romSize) g_cardAddr &= (g_romSize - 1) | 0xFFF;
#endif
        if (g_cardAddr < 0x8000) g_cardAddr = 0x8000 + (g_cardAddr & 0x1FF);
        {
            static int log = -1;
            if (log < 0) log = getenv("RH_CARDLOG") ? 1 : 0;
            if (log) fprintf(stderr, "card %llu %08X\n", (unsigned long long)hw_now(), g_cardAddr);
        }
#ifndef RT_ROM_STREAM
        {
            /* RH_ROMTRACE=FILE: the 32 KB blocks of the image in the order the game reads
             * them. tools/dc_romnext.py makes the Dreamcast's read-ahead table from it. */
            static FILE *trace;
            static int on = -1;
            static u32 last = 0xFFFFFFFFu;
            if (on < 0) {
                const char *e = getenv("RH_ROMTRACE");
                trace = e ? fopen(e, "w") : NULL;
                on = trace != NULL;
            }
            if (on && (g_cardAddr >> 15) != last) {
                last = g_cardAddr >> 15;
                fprintf(trace, "%u\n", (unsigned)last);
                fflush(trace);
            }
        }
#endif
    } else {
        g_cardAddr = 0;
    }
    if (g_cardLen == 0) { card_finish(); return; }
#ifdef CARD_WAIT
    g_cardWait = g_cardSpin = FALSE;
    if (card_waits() && g_cardMode == 0xB7 && !boot_rom_ready(g_cardAddr)) {
        g_cardWait = TRUE; /* not ready: card_poll sets the flag */
        boot_rom_misses++;
        if (g_cardWaitLog < 0) g_cardWaitLog = getenv("RH_WAITLOG") ? 1 : 0;
        g_cardWaitAt = hw_now();
        return;
    }
#endif
    g_romctrl |= 0x00800000; /* data ready */
    io_dma_trigger(HW_ARM9, 5);
    io_dma_trigger(HW_ARM7, 2);
}

static u32 card_read_data(void)
{
    u32 v;
    if (g_cardPos >= g_cardLen) return 0xFFFFFFFFu;
    switch (g_cardMode) {
    case 0xB7: {
        /* reads stay inside the current 4 KB page */
        u32 a = (g_cardAddr & ~0xFFFu) | ((g_cardAddr + g_cardPos) & 0xFFF);
        v = card_rom_word(a);
        break;
    }
    case 0xB8: case 0x90: v = g_cardChipId; break;
    case 0x00: v = card_rom_word(g_cardPos & 0xFFF); break;
    default: v = 0xFFFFFFFFu; break;
    }
    g_cardPos += 4;
    if (g_cardPos >= g_cardLen) card_finish();
    return v;
}

static void auxspi_write_data(u8 v)
{
    BOOL hold = (g_auxspicnt & 0x40) != 0;
    if (!(g_auxspicnt & 0x2000)) return; /* not in backup (SPI) mode */
    g_auxspidata = backup_spi_transfer(v, hold);
    {
        static int log = -1;
        if (log < 0) log = getenv("RH_SAVELOG") != NULL;
        if (log) fprintf(stderr, "%02X>%02X%s ", v, g_auxspidata, hold ? "" : " |\n");
    }
    if (!hold) backup_spi_deselect();
}

/* ------------------------------------------------------------------ math (ARM9) */

/* hi * 2^32 / den, the game's fixed-point division. The SH-4 has no 64-bit divide and the
 * library's is slow, so the whole part is a 32-bit division and the fraction comes from a
 * double, corrected with the remainder. FALSE if the operands do not fit. */
static BOOL div_fraction(s32 hi, s64 den)
{
    const u32 n = hi < 0 ? 0u - (u32)hi : (u32)hi, d = den < 0 ? 0u - (u32)den : (u32)den;
    const BOOL neg = (hi < 0) != (den < 0);
    u32 whole, frac, left;
    double f;
    s64 rem, q;
    if (den != (s32)den || n >= 0x80000000u || d >= 0x80000000u) return FALSE;
    whole = (u32)((s32)n / (s32)d);
    left = n - whole * d;
    f = (double)(s32)left * 4294967296.0 / (double)(s32)d;
    frac = f >= 2147483648.0 ? (u32)(s32)(f - 2147483648.0) + 0x80000000u : (u32)(s32)f;
    rem = (s64)(((u64)left << 32) - (u64)frac * d);
    if (rem < 0) {
        frac--;
        rem += d;
    } else if (rem >= (s64)d) {
        frac++;
        rem -= d;
    }
    q = (s64)((u64)whole << 32 | frac);
    g_divres = neg ? -q : q;
    g_divrem = hi < 0 ? -rem : rem;
    return TRUE;
}

static void div_calc(void)
{
    s64 num, den;
    int mode = g_divcnt & 3;
    num = mode == 0 ? (s64)(s32)g_divnum : g_divnum;
    den = mode == 2 ? g_divden : (s64)(s32)g_divden;
    if (g_divden == 0) g_divcnt |= 0x4000; else g_divcnt &= ~0x4000;
    if (den == 0) {
        g_divres = num < 0 ? 1 : -1;
        g_divrem = num;
        return;
    }
    if (num == (s64)0x8000000000000000ll && den == -1) {
        g_divres = num;
        g_divrem = 0;
        return;
    }
    if (num == (s32)num && den == (s32)den && !(num == -0x80000000ll && den == -1)) {
        s32 q = (s32)num / (s32)den; /* avoids the slow 64-bit divide on the SH-4 */
        g_divres = q;
        g_divrem = (s32)num - q * (s32)den;
        return;
    }
    if ((u32)num == 0 && div_fraction((s32)(num >> 32), den)) return;
    g_divres = num / den;
    g_divrem = (s64)((u64)num - (u64)g_divres * (u64)den); /* num % den */
}

static void div_update(void)
{
    if (g_divDirty) {
        g_divDirty = FALSE;
        div_calc();
    }
}

RT_LATE static void sqrt_calc_wide(u64 v)
{
    u64 r = 0, bit;
    bit = 1ull << 62;
    while (bit > v) bit >>= 2;
    while (bit) {
        if (v >= r + bit) { v -= r + bit; r = (r >> 1) + bit; }
        else r >>= 1;
        bit >>= 2;
    }
    g_sqrtres = (u32)r;
}

/* Square root. Below 2^46 a float's root is within one of the integer root and is corrected.
 * Convert at most 31 bits, because the SH-4 does that in hardware and 64-bit integers with a
 * library call. */
static void sqrt_calc(void)
{
    u64 v = (g_sqrtcnt & 1) ? g_sqrtparam : (u32)g_sqrtparam;
    if (v < (1ull << 46)) {
        u32 e = (u32)sqrtf(v < 0x80000000u ? (float)(s32)(u32)v : (float)(s32)(u32)(v >> 16) * 65536.0f);
        while ((u64)e * e > v) e--;
        while ((u64)(e + 1) * (e + 1) <= v) e++;
        g_sqrtres = e;
        return;
    }
    if (v < (1ull << 62)) {
        /* A double's root is within one of the integer root here. The two halves are converted
         * 31 bits at a time, for the reason above. */
        const u32 hi = (u32)(v >> 32), lo = (u32)v;
        const double d = ((double)(s32)(hi >> 1) * 2.0 + (double)(hi & 1)) * 4294967296.0 +
                         ((double)(s32)(lo >> 1) * 2.0 + (double)(lo & 1));
        u32 e = (u32)(s32)sqrt(d);
        while ((u64)e * e > v) e--;
        while ((u64)(e + 1) * (e + 1) <= v) e++;
        g_sqrtres = e;
        return;
    }
    sqrt_calc_wide(v);
}

static void sqrt_update(void)
{
    if (g_sqrtDirty) {
        g_sqrtDirty = FALSE;
        sqrt_calc();
    }
}

/* Direct use of the two units by the natives (natives_lib.c). The registers are left as a
 * program that used them would leave them. */
s64 io_divide64(s64 num, s32 den)
{
    g_divcnt = (u16)((g_divcnt & ~3u) | 1); /* 64 by 32 bits */
    g_divnum = num;
    g_divden = (s64)(u64)(u32)den;
    g_divDirty = FALSE;
    div_calc();
    return g_divres;
}

u32 io_sqrt64(u64 v)
{
    g_sqrtcnt |= 1; /* 64 bits */
    g_sqrtparam = v;
    g_sqrtDirty = FALSE;
    sqrt_calc();
    return g_sqrtres;
}

/* ------------------------------------------------------------------ display timing */

/* No touch sampling: always on the Dreamcast, with RH_NOTOUCH=1 on the PC. The ARM7 samples the
 * touch screen from a V-count alarm, its only use of that interrupt
 * (TP_RequestAutoSamplingStart, 0x0200DCD4). The interrupt is not raised, so the game keeps its
 * last sample, "not touched". Works with save states made with sampling on too. */
#ifdef _arch_dreamcast
#define g_noTouch 1
#else
static int g_noTouch;
#endif

/* X, Y, pen-down and the hinge read by host code: always on the Dreamcast, with RH_NOXYALARM=1
 * on the PC. The ARM7 has an alarm about four times a frame that copies EXTKEYIN to 0x027FFFA8
 * (handler 0x037FEA50), and it takes a large part of the ARM7's time.
 *
 * Here that alarm is taken out of the queue, as OS_CancelAlarm does, and the word is written at
 * the start of every frame. Only change the queue while the ARM7 is halted, since it never halts
 * inside a critical section. The check every frame also catches an alarm from a save state or
 * one the SDK sets again. */
#define XY_HANDLER 0x037FEA50u
#define XY_QUEUE 0x03807FC0u /* OSi_AlarmQueue: head at +4, tail at +8 */
#define XY_WORD 0x003FFFA8u  /* 0x027FFFA8 in main RAM */
#ifdef _arch_dreamcast
#define g_noXyAlarm 1
#else
static int g_noXyAlarm;
#endif

static u16 extkeyin(void);
/* The ARM7's memory at 0x037F8000-0x0380FFFF: the shared WRAM, all of which is the ARM7's
 * (xy_frame checks that), then its own. */
static u8 *xy_mem(u32 a) { return (a & 0x00800000u) ? rt_arm7_wram + (a & 0xFFFC) : hw_shared_wram + (a & 0x7FFC); }
static u32 xy_ld(u32 a) { return RT_LD32(xy_mem(a)); }
static void xy_st(u32 a, u32 v) { RT_ST32(xy_mem(a), v); }
static BOOL xy_ptr(u32 a) { return a - 0x037F8000u < 0x00018000u && !(a & 3); }

static void xy_frame(void)
{
    u32 a, ext = extkeyin();
    int k;
    if (!rt_cpu7.halted || (hw_wramcnt & 3) != 3) return;
    /* only if the handler is the code this was written for */
    if (xy_ld(XY_HANDLER) != 0xE92D4038u || xy_ld(XY_HANDLER + 0x3C) != 0x04000136u) return;
    for (a = xy_ld(XY_QUEUE + 4), k = 0; xy_ptr(a) && k < 16; a = xy_ld(a + 0x18), k++) {
        u32 prev, next;
        if (xy_ld(a) != XY_HANDLER) continue;
        prev = xy_ld(a + 0x14);
        next = xy_ld(a + 0x18);
        if ((prev && !xy_ptr(prev)) || (next && !xy_ptr(next))) return;
        if (prev) xy_st(prev + 0x18, next);
        else xy_st(XY_QUEUE + 4, next);
        if (next) xy_st(next + 0x14, prev);
        else xy_st(XY_QUEUE + 8, prev);
        xy_st(a, 0);
        break;
    }
    /* X, Y and pen-down are bits 10, 11 and 13, the hinge is bit 15 */
    RT_ST16(hw_main_ram + XY_WORD, (u16)(((ext & 0xB) << 10) | ((ext & 0x80) ? 0x8000u : 0)));
}

void io_line_start(int line)
{
    int cpu;
    g_vcount = (u16)line;
#ifdef CARD_WAIT
    if (g_cardWait) card_poll();
#endif
    if (line == 0 && g_noXyAlarm) xy_frame();
    for (cpu = 0; cpu < 2; cpu++) {
        u16 ds = g_io[cpu].dispstat;
        u32 lyc = ((ds >> 8) & 0xFF) | ((ds & 0x80) << 1);
        ds &= ~0x0002; /* hblank off */
        if (line == 192) {
            ds |= 1;
            if (ds & 0x08) hw_irq_raise(cpu, IRQ_VBLANK);
        } else if (line == 262) {
            ds &= ~1;
        }
        if ((u32)line == lyc) {
            ds |= 4;
            if ((ds & 0x20) && !(g_noTouch && cpu == HW_ARM7)) hw_irq_raise(cpu, IRQ_VCOUNT);
        } else {
            ds &= ~4;
        }
        g_io[cpu].dispstat = ds;
    }
    if (line == 192) {
        io_dma_trigger(HW_ARM9, 1);
        io_dma_trigger(HW_ARM7, 1);
    }
    if (line == 0) io_dma_trigger(HW_ARM9, 3);
}

void io_hblank(int line)
{
    int cpu;
    for (cpu = 0; cpu < 2; cpu++) {
        g_io[cpu].dispstat |= 2;
        if (g_io[cpu].dispstat & 0x10) hw_irq_raise(cpu, IRQ_HBLANK);
    }
    if (line < 192) io_dma_trigger(HW_ARM9, 2);
}

/* For sched_frame, which steps over lines while both CPUs are halted. Returns the first line
 * after `line` whose start does more than count: the start or end of V-blank or a V-count
 * match. Returns line + 1 if H-blanks raise an interrupt or start a DMA. */
int io_line_event(int line)
{
    int cpu, ch, next = line < 192 ? 192 : line < 262 ? 262 : HW_LINES_PER_FRAME;
    for (cpu = 0; cpu < 2; cpu++) {
        u16 ds = g_io[cpu].dispstat;
        int lyc = ((ds >> 8) & 0xFF) | ((ds & 0x80) << 1);
        if (ds & 0x10) return line + 1;
        if (lyc > line && lyc < next) next = lyc;
    }
    for (ch = 0; ch < 4; ch++) {
        u32 cnt = g_io[HW_ARM9].dma[ch].cnt;
        if ((cnt & 0x80000000u) && ((cnt >> 27) & 7) == 2) return line + 1;
    }
    return next;
}

/* Leaves the state io_line_start and io_hblank would have after the lines up to `last`, none of
 * which may be one io_line_event stops at. */
void io_lines_skipped(int last)
{
    int cpu;
    g_vcount = (u16)last;
    for (cpu = 0; cpu < 2; cpu++) g_io[cpu].dispstat = (u16)((g_io[cpu].dispstat & ~0x0004) | 2);
}

/* ------------------------------------------------------------------ register access */

static u16 keyinput(void) { return (u16)(0x3FF & ~(hw_input.keys & 0x3FF)); }

static u16 extkeyin(void)
{
    u16 v = 0x007F;
    if (hw_input.keys & 0x0400) v &= ~1;
    if (hw_input.keys & 0x0800) v &= ~2;
    if (hw_input.penDown) v &= ~0x40;
    if (hw_input.lidClosed) v |= 0x80;
    return v;
}

void io_reset(void)
{
    memset(g_io, 0, sizeof g_io);
    memset(g_fifo, 0, sizeof g_fifo);
    g_timerNextOk = FALSE;
    g_io[0].fifocnt = g_io[1].fifocnt = 0;
    g_io[0].postflg = g_io[1].postflg = 1;
    g_romctrl = 0;
    g_auxspicnt = 0;
    g_cardLen = g_cardPos = 0;
#ifndef _arch_dreamcast
    g_noTouch = getenv("RH_NOTOUCH") != NULL;
    g_noXyAlarm = getenv("RH_NOXYALARM") != NULL;
#endif
}

/* RH_IOMISS: reports each I/O register that reaches the plain-storage fallback, once. */
static void io_miss(int cpu, u32 off, int write)
{
    static int on = -1;
    static u8 seen[2][2][0x1000 / 4];
    if (on < 0) on = getenv("RH_IOMISS") != NULL;
    if (!on || off >= 0x1000 || seen[cpu & 1][write][off >> 2]) return;
    seen[cpu & 1][write][off >> 2] = 1;
    fprintf(stderr, "iomiss cpu%d %s %08X\n", cpu ? 7 : 9, write ? "write" : "read", 0x04000000u | (off & ~3u));
}

#ifdef RT_IOSTAT /* prints the average reads and writes of each register a frame */
static u32 s_statR[2][0x800], s_statW[2][0x800], s_statHi[2][2];
#define IOSTAT(t, cpu, a) \
    do { \
        if ((a) < 0x04002000) t[cpu][((a) & 0x1FFC) >> 2]++; \
        else s_statHi[cpu][t == s_statW]++; \
    } while (0)
void io_stat_frame(void)
{
    static int frames;
    int cpu, k, i, n;
    if (++frames < 120) return;
    for (cpu = 0; cpu < 2; cpu++) {
        for (k = 0; k < 2; k++) {
            u32 (*t)[0x800] = k ? s_statW : s_statR;
            u32 total = 0;
            for (i = 0; i < 0x800; i++) total += t[cpu][i];
            printf("[iostat] arm%d %s %u a frame, above 0x04002000 %u:", cpu ? 7 : 9, k ? "writes" : "reads",
                   total / frames, s_statHi[cpu][k] / frames);
            for (n = 0; n < 14; n++) {
                int best = 0;
                for (i = 1; i < 0x800; i++)
                    if (t[cpu][i] > t[cpu][best]) best = i;
                if (!t[cpu][best]) break;
                printf(" %03X:%u", best << 2, t[cpu][best] / frames);
                t[cpu][best] = 0;
            }
            printf("\n");
        }
    }
    memset(s_statR, 0, sizeof s_statR);
    memset(s_statW, 0, sizeof s_statW);
    memset(s_statHi, 0, sizeof s_statHi);
    frames = 0;
}
#else
#define IOSTAT(t, cpu, a)
#endif

static int s_iolog = -1; /* RH_IOLOG: -1 until it is read */
extern int rt_fnprof_on; /* RH_FNPROF (interp.c) */
void rt_fnprof_io(int cpu, u32 addr, int write);

u32 io_read32(int cpu, u32 a)
{
    CpuIo *io = &g_io[cpu];
    u32 off = a & 0x00FFFFFF;
    IOSTAT(s_statR, cpu, a);
#ifdef RT_COUNTERS
    if (RT_UNLIKELY(rt_fnprof_on)) rt_fnprof_io(cpu, a, 0);
    ep_dev(cpu, a);
#endif
    /* IME, IE and IF first: the SDK's critical sections use them far more often than the other
     * registers, apart from the geometry ports */
    if (a - 0x04000208u <= 0xCu) {
        if (off == 0x208) return io->ime;
        if (off == 0x210) return io->ie;
        if (off == 0x214) return io->ifl;
    }
    if (a >= 0x04100000) {
        if (a == 0x04100000) return fifo_recv(cpu);
        if (a == 0x04100010) return card_read_data();
        return 0;
    }
    if (cpu == HW_ARM9) {
        if (off == 0x60 || (off >= 0x320 && off < 0x6A4)) {
#ifdef RT_COUNTERS
            gpu3d_read_lr = rt_cpu9.r[14];
#endif
            return gpu3d_read32(a);
        }
        if (off < 0x70 && off != 0x04) return gpu2d_read32(a);
        if (off >= 0x1000 && off < 0x1070) return gpu2d_read32(a);
        if (off == 0x304) return gpu2d_read32(a);
        if (off >= 0x240 && off < 0x24C) return vram_read32(a);
    } else {
        if (off >= 0x400 && off < 0x520) return sound_read32(a);
        if (off == 0x1C0) return spi_read32(a);
        if (off == 0x138) return rtc_read32(a);
        if (off == 0x240) {
            /* VRAMSTAT: banks C/D mapped to the ARM7; WRAMSTAT: the WRAMCNT split */
            u32 cnt = vram_read32(0x04000240), cntW = vram_read32(0x04000244);
            u32 c = (cnt >> 16) & 0xFF, d = (cnt >> 24) & 0xFF;
            u32 stat = ((c & 0x87) == 0x82 ? 1u : 0u) | ((d & 0x87) == 0x82 ? 2u : 0u);
            return stat | (((cntW >> 24) & 3) << 8);
        }
    }
    switch (off) {
    case 0x004: return io->dispstat | ((u32)g_vcount << 16);
    case 0x0B0: case 0x0BC: case 0x0C8: case 0x0D4: return io->dma[(off - 0xB0) / 12].sad;
    case 0x0B4: case 0x0C0: case 0x0CC: case 0x0D8: return io->dma[(off - 0xB4) / 12].dad;
    case 0x0B8: case 0x0C4: case 0x0D0: case 0x0DC: return io->dma[(off - 0xB8) / 12].cnt;
    case 0x0E0: case 0x0E4: case 0x0E8: case 0x0EC: return io->dmaFill[(off - 0xE0) / 4];
    case 0x100: case 0x104: case 0x108: case 0x10C: return timer_read(cpu, (off - 0x100) / 4);
    case 0x130: {
        static int keylog = -1;
        if (keylog < 0) keylog = getenv("RH_KEYLOG") != NULL;
        if (keylog && hw_input.keys)
            fprintf(stderr, "keyread cpu%d t=%llu keys=%03X\n", cpu ? 7 : 9, (unsigned long long)hw_now(), keyinput());
        return keyinput() | ((u32)io->keycnt << 16);
    }
    case 0x134: return cpu == HW_ARM7 ? (0x8000u | ((u32)extkeyin() << 16)) : 0;
    case 0x180: {
        u32 in = (g_io[cpu ^ 1].ipcsync >> 8) & 0xF;
        return (io->ipcsync & 0x4F00) | in;
    }
    case 0x184: return fifocnt_read(cpu);
    case 0x1A0: return g_auxspicnt | ((u32)g_auxspidata << 16);
    case 0x1A4:
#ifdef CARD_WAIT
        /* a read while the block is on its way means that the ARM9 waits for the card
         * (io_card_spinning) */
        if (g_cardWait && cpu == HW_ARM9) {
            card_poll();
            if (g_cardWait) g_cardSpin = TRUE;
        }
#endif
        return g_romctrl;
    case 0x1A8: return g_cardCmd[0] | (g_cardCmd[1] << 8) | (g_cardCmd[2] << 16) | ((u32)g_cardCmd[3] << 24);
    case 0x1AC: return g_cardCmd[4] | (g_cardCmd[5] << 8) | (g_cardCmd[6] << 16) | ((u32)g_cardCmd[7] << 24);
    case 0x204: return io->exmemcnt;
    case 0x208: return io->ime;
    case 0x210: return io->ie;
    case 0x214: return io->ifl;
    case 0x280: if (cpu == HW_ARM9) { div_update(); return g_divcnt; } break;
    case 0x290: if (cpu == HW_ARM9) return (u32)g_divnum; break;
    case 0x294: if (cpu == HW_ARM9) return (u32)((u64)g_divnum >> 32); break;
    case 0x298: if (cpu == HW_ARM9) return (u32)g_divden; break;
    case 0x29C: if (cpu == HW_ARM9) return (u32)((u64)g_divden >> 32); break;
    case 0x2A0: if (cpu == HW_ARM9) { div_update(); return (u32)g_divres; } break;
    case 0x2A4: if (cpu == HW_ARM9) { div_update(); return (u32)((u64)g_divres >> 32); } break;
    case 0x2A8: if (cpu == HW_ARM9) { div_update(); return (u32)g_divrem; } break;
    case 0x2AC: if (cpu == HW_ARM9) { div_update(); return (u32)((u64)g_divrem >> 32); } break;
    case 0x2B0: if (cpu == HW_ARM9) { sqrt_update(); return g_sqrtcnt; } break;
    case 0x2B4: if (cpu == HW_ARM9) { sqrt_update(); return g_sqrtres; } break;
    case 0x2B8: if (cpu == HW_ARM9) return (u32)g_sqrtparam; break;
    case 0x2BC: if (cpu == HW_ARM9) return (u32)(g_sqrtparam >> 32); break;
    case 0x300: return io->postflg;
    case 0x304: return io->powcnt2;
    default: break;
    }
    io_miss(cpu, off, 0);
    if (off < 0x1000) return io->misc[off >> 2];
    return 0;
}

void io_write16(int cpu, u32 addr, u32 val)
{
    io_write32(cpu, addr & ~3u, (val & 0xFFFF) << ((addr & 2) * 8), 0xFFFFu << ((addr & 2) * 8));
}

#define MERGE(reg, v, m) ((reg) = ((reg) & ~(m)) | ((v) & (m)))

/* The ARM9's divider and square root (0x04000280-0x040002BF). bus.c sends these addresses here
 * directly, because the game's fixed-point and distance functions use them constantly and the
 * general functions are large. Otherwise the same as io_read32 and io_write32. */
u32 io9_math_read32(u32 a)
{
    IOSTAT(s_statR, HW_ARM9, a);
#ifdef RT_COUNTERS
    if (RT_UNLIKELY(rt_fnprof_on)) rt_fnprof_io(HW_ARM9, a, 0);
    ep_dev(HW_ARM9, a);
#endif
    switch ((a >> 2) & 15) {
    case 0x0: div_update(); return g_divcnt;
    case 0x4: return (u32)g_divnum;
    case 0x5: return (u32)((u64)g_divnum >> 32);
    case 0x6: return (u32)g_divden;
    case 0x7: return (u32)((u64)g_divden >> 32);
    case 0x8: div_update(); return (u32)g_divres;
    case 0x9: div_update(); return (u32)((u64)g_divres >> 32);
    case 0xA: div_update(); return (u32)g_divrem;
    case 0xB: div_update(); return (u32)((u64)g_divrem >> 32);
    case 0xC: sqrt_update(); return g_sqrtcnt;
    case 0xD: sqrt_update(); return g_sqrtres;
    case 0xE: return (u32)g_sqrtparam;
    case 0xF: return (u32)(g_sqrtparam >> 32);
    }
    return io_read32(HW_ARM9, a); /* 0x284 to 0x28C */
}

void io9_math_write32(u32 a, u32 v, u32 m)
{
    if (RT_UNLIKELY(s_iolog != 0)) { /* RH_IOLOG is on or not read yet */
        io_write32(HW_ARM9, a, v, m);
        return;
    }
    IOSTAT(s_statW, HW_ARM9, a);
#ifdef RT_COUNTERS
    if (RT_UNLIKELY(rt_fnprof_on)) rt_fnprof_io(HW_ARM9, a, 1);
    ep_dev(HW_ARM9, a);
#endif
    switch ((a >> 2) & 15) {
    case 0x0: MERGE(g_divcnt, (u16)v, (u16)(m & 3)); g_divDirty = TRUE; return;
    case 0x4: { u64 x = (u64)g_divnum; MERGE(x, (u64)v, (u64)m); g_divnum = (s64)x; g_divDirty = TRUE; } return;
    case 0x5: { u64 x = (u64)g_divnum; MERGE(x, (u64)v << 32, (u64)m << 32); g_divnum = (s64)x; g_divDirty = TRUE; } return;
    case 0x6: { u64 x = (u64)g_divden; MERGE(x, (u64)v, (u64)m); g_divden = (s64)x; g_divDirty = TRUE; } return;
    case 0x7: { u64 x = (u64)g_divden; MERGE(x, (u64)v << 32, (u64)m << 32); g_divden = (s64)x; g_divDirty = TRUE; } return;
    case 0xC: MERGE(g_sqrtcnt, (u16)v, (u16)(m & 1)); g_sqrtDirty = TRUE; return;
    case 0xE: MERGE(g_sqrtparam, (u64)v, (u64)m); g_sqrtDirty = TRUE; return;
    case 0xF: MERGE(g_sqrtparam, (u64)v << 32, (u64)m << 32); g_sqrtDirty = TRUE; return;
    }
    io_write32(HW_ARM9, a, v, m);
}

void io_write32(int cpu, u32 a, u32 v, u32 m)
{
    CpuIo *io = &g_io[cpu];
    u32 off = a & 0x00FFFFFF;
    IOSTAT(s_statW, cpu, a);
#ifdef RT_COUNTERS
    if (RT_UNLIKELY(rt_fnprof_on)) rt_fnprof_io(cpu, a, 1);
    ep_dev(cpu, a);
#endif
    if (RT_UNLIKELY(s_iolog != 0)) {
        if (s_iolog < 0) s_iolog = getenv("RH_IOLOG") != NULL;
        if (s_iolog) fprintf(stderr, "t=%llu cpu%d W %08X=%08X m=%08X\n", (unsigned long long)hw_now(), cpu ? 7 : 9, a, v, m);
    }
    if (a - 0x04000208u <= 0xCu) { /* IME, IE, IF: first, as in io_read32 */
        if (off == 0x208) { MERGE(io->ime, v, m & 1); return; }
        if (off == 0x210) { MERGE(io->ie, v, m); return; }
        if (off == 0x214) { io->ifl &= ~(v & m); return; }
    }
    if (a >= 0x04100000) return;
    if (cpu == HW_ARM9) {
        if (off == 0x60 || (off >= 0x320 && off < 0x6A4)) { gpu3d_write32(a, v, m); return; }
        if (off < 0x70 && off != 0x04) { gpu2d_write32(a, v, m); return; }
        if (off >= 0x1000 && off < 0x1070) { gpu2d_write32(a, v, m); return; }
        if (off == 0x304) { gpu2d_write32(a, v, m); return; }
        if (off >= 0x240 && off < 0x24C) { vram_write32(a, v, m); return; }
    } else {
        if (off >= 0x400 && off < 0x520) { sound_run(); sound_write32(a, v, m); return; }
        if (off == 0x1C0) { spi_write32(a, v, m); return; }
        if (off == 0x138) { rtc_write32(a, v, m); return; }
    }
    switch (off) {
    case 0x004:
        if (m & 0xFFFF) {
            u16 keep = io->dispstat & 0x0007;
            MERGE(io->dispstat, (u16)v, (u16)m);
            io->dispstat = (io->dispstat & ~0x0007) | keep;
        }
        return;
    case 0x0B0: case 0x0BC: case 0x0C8: case 0x0D4: dma_write(cpu, (off - 0xB0) / 12, 0, v, m); return;
    case 0x0B4: case 0x0C0: case 0x0CC: case 0x0D8: dma_write(cpu, (off - 0xB4) / 12, 1, v, m); return;
    case 0x0B8: case 0x0C4: case 0x0D0: case 0x0DC: dma_write(cpu, (off - 0xB8) / 12, 2, v, m); return;
    case 0x0E0: case 0x0E4: case 0x0E8: case 0x0EC: MERGE(io->dmaFill[(off - 0xE0) / 4], v, m); return;
    case 0x100: case 0x104: case 0x108: case 0x10C: timer_write(cpu, (off - 0x100) / 4, v, m); return;
    case 0x130: if (m & 0xFFFF0000u) io->keycnt = (u16)(v >> 16); return;
    case 0x180:
        if (m & 0xFF00) {
            static int ipclog = -1;
            io->ipcsync = (u16)((io->ipcsync & ~0x4F00) | (v & 0x4F00));
            if (ipclog < 0) ipclog = getenv("RH_IPCLOG") != NULL;
            if (ipclog) fprintf(stderr, "t=%llu cpu%d IPCSYNC out=%X\n", (unsigned long long)hw_now(), cpu == HW_ARM9 ? 9 : 7, (v >> 8) & 0xF);
            if ((v & 0x2000) && (g_io[cpu ^ 1].ipcsync & 0x4000)) hw_irq_raise(cpu ^ 1, IRQ_IPC_SYNC);
        }
        return;
    case 0x184:
        if (m & 0xFFFF) {
            u16 nv = (u16)v;
            if (nv & 0x0008) g_fifo[cpu].n = 0, g_fifo[cpu].head = 0;
            if (nv & 0x4000) io->fifocnt &= ~0x4000;
            io->fifocnt = (u16)((io->fifocnt & 0x4000) | (nv & 0x8404));
            fifo_irqs();
        }
        return;
    case 0x188: fifo_send(cpu, v); return;
    case 0x1A0:
        if (m & 0x0000FFFF) g_auxspicnt = (u16)((g_auxspicnt & ~(m & 0xFFFF)) | (v & m & 0xFFFF));
        if (m & 0x00FF0000) auxspi_write_data((u8)(v >> 16));
        return;
    case 0x1A4:
        g_romctrl = (g_romctrl & ~m) | (v & m);
        if ((m & 0xFF000000u) && (v & 0x80000000u)) card_start();
        return;
    case 0x1A8: {
        int i;
        for (i = 0; i < 4; i++) if (m & (0xFFu << (8 * i))) g_cardCmd[i] = (u8)(v >> (8 * i));
        return;
    }
    case 0x1AC: {
        int i;
        for (i = 0; i < 4; i++) if (m & (0xFFu << (8 * i))) g_cardCmd[4 + i] = (u8)(v >> (8 * i));
        return;
    }
    case 0x204: MERGE(io->exmemcnt, (u16)v, (u16)m); return;
    case 0x208: MERGE(io->ime, v, m & 1); return;
    case 0x210: MERGE(io->ie, v, m); return;
    case 0x214: io->ifl &= ~(v & m); return;
    case 0x280: if (cpu == HW_ARM9) { MERGE(g_divcnt, (u16)v, (u16)(m & 3)); g_divDirty = TRUE; } return;
    case 0x290: if (cpu == HW_ARM9) { u64 x = (u64)g_divnum; MERGE(x, (u64)v, (u64)m); g_divnum = (s64)x; g_divDirty = TRUE; } return;
    case 0x294: if (cpu == HW_ARM9) { u64 x = (u64)g_divnum; MERGE(x, (u64)v << 32, (u64)m << 32); g_divnum = (s64)x; g_divDirty = TRUE; } return;
    case 0x298: if (cpu == HW_ARM9) { u64 x = (u64)g_divden; MERGE(x, (u64)v, (u64)m); g_divden = (s64)x; g_divDirty = TRUE; } return;
    case 0x29C: if (cpu == HW_ARM9) { u64 x = (u64)g_divden; MERGE(x, (u64)v << 32, (u64)m << 32); g_divden = (s64)x; g_divDirty = TRUE; } return;
    case 0x2B0: if (cpu == HW_ARM9) { MERGE(g_sqrtcnt, (u16)v, (u16)(m & 1)); g_sqrtDirty = TRUE; } return;
    case 0x2B8: if (cpu == HW_ARM9) { MERGE(g_sqrtparam, (u64)v, (u64)m); g_sqrtDirty = TRUE; } return;
    case 0x2BC: if (cpu == HW_ARM9) { MERGE(g_sqrtparam, (u64)v << 32, (u64)m << 32); g_sqrtDirty = TRUE; } return;
    case 0x300:
        if (m & 0xFF) io->postflg = (u8)(v & 1) | (io->postflg & 1);
        return;
    case 0x304: if (cpu == HW_ARM7) MERGE(io->powcnt2, (u16)v, (u16)m); return;
    default: break;
    }
    io_miss(cpu, off, 1);
    if (off < 0x1000) MERGE(io->misc[off >> 2], v, m);
}

/* ------------------------------------------------------------------ save states */

void io_state(HwState *s)
{
    hw_state_section(s, "io");
    HW_STATE_VAL(s, g_io);
    g_timerNextOk = FALSE;
    HW_STATE_VAL(s, g_fifo);
    div_update(); /* the state holds finished results */
    sqrt_update();
    HW_STATE_VAL(s, g_divcnt);
    HW_STATE_VAL(s, g_sqrtcnt);
    HW_STATE_VAL(s, g_divnum);
    HW_STATE_VAL(s, g_divden);
    HW_STATE_VAL(s, g_divres);
    HW_STATE_VAL(s, g_divrem);
    HW_STATE_VAL(s, g_sqrtparam);
    HW_STATE_VAL(s, g_sqrtres);
    HW_STATE_VAL(s, g_cardCmd);
    HW_STATE_VAL(s, g_romctrl);
    HW_STATE_VAL(s, g_auxspicnt);
    HW_STATE_VAL(s, g_auxspidata);
    HW_STATE_VAL(s, g_cardPos);
    HW_STATE_VAL(s, g_cardLen);
    HW_STATE_VAL(s, g_cardAddr);
    HW_STATE_VAL(s, g_cardMode);
    HW_STATE_VAL(s, g_cardChipId);
    HW_STATE_VAL(s, g_vcount);
}
