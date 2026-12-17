/*
 * Sampling profiler. tools/dc_profile.py turns its output into function names.
 *
 * RH_SAMPLE=FIRST,COUNT[,PARITY] samples COUNT frames from FIRST on, about 4000 times a second.
 * PARITY 0 or 1: only even or odd frames.
 * - RH_SAMPLE_OUT=FILE: write to a file (/sd/..., /pc/...) instead of the console
 * - RH_SAMPLE_ABS=1: FIRST is the game's frame number, not frames since boot
 * - RH_SAMPLE_WHEN=ADDR: PARITY tests whether this word in main RAM is nonzero instead. The main
 *   loop's `swapped` (02162860) is the usual one.
 */
#include <kos.h>
#include <arch/timer.h>
#include <stdio.h>
#include <stdlib.h>

#include "port/platform.h"
#include "dc_sample.h"
#include "hw.h"

#define SLOTS 16384 /* power of two */

typedef struct Slot {
    u32 addr, n;
} Slot;

typedef struct Pair {
    u32 pc, pr, n;
} Pair;

static Slot sPc[SLOTS], sPr[SLOTS];
static Pair sPair[SLOTS]; /* pc and pr together, to see who called a sampled leaf function */
static u32 sLost, sTotal;
static long sFirst = -1, sCount, sFrame;
static int sState; /* 0 off, 1 waiting, 2 sampling, 3 done */
static int sParity = -1, sOn;
static u32 sWhen; /* RH_SAMPLE_WHEN */

static void count(Slot *t, u32 a) {
    u32 h = (a * 2654435761u) >> 18, i;
    for (i = 0; i < 64; i++) {
        Slot *s = &t[(h + i) & (SLOTS - 1)];
        if (s->addr == a) {
            s->n++;
            return;
        }
        if (!s->addr) {
            s->addr = a;
            s->n = 1;
            return;
        }
    }
    sLost++;
}

static void count_pair(u32 pc, u32 pr) {
    u32 h = ((pc ^ (pr * 0x9E3779B1u)) * 2654435761u) >> 18, i;
    for (i = 0; i < 64; i++) {
        Pair *s = &sPair[(h + i) & (SLOTS - 1)];
        if (s->pc == pc && s->pr == pr) {
            s->n++;
            return;
        }
        if (!s->pc) {
            s->pc = pc;
            s->pr = pr;
            s->n = 1;
            return;
        }
    }
    sLost++;
}

static void on_tick(irq_t code, irq_context_t *ctx, void *data) {
    (void)code;
    (void)data;
    timer_clear(TMU1);
    if (sState != 2 || !sOn) return;
    sTotal++;
    count(sPc, ctx->pc);
    count(sPr, ctx->pr);
    count_pair(ctx->pc, ctx->pr);
}

void DcSample_Init(void) {
    const char *e = getenv("RH_SAMPLE");
    char *end;
    if (!e) return;
    sFirst = strtol(e, &end, 10);
    sCount = *end == ',' ? strtol(end + 1, &end, 10) : 300;
    if (*end == ',') sParity = (int)strtol(end + 1, NULL, 10) & 1;
    if (getenv("RH_SAMPLE_WHEN")) sWhen = (u32)strtoul(getenv("RH_SAMPLE_WHEN"), NULL, 16);
    sState = 1;
    irq_set_handler(EXC_TMU1_TUNI1, on_tick, NULL);
    timer_prime(TMU1, 4000, 1);
    timer_clear(TMU1);
    timer_start(TMU1);
    printf("[rhdc] sampling frames %ld to %ld\n", sFirst, sFirst + sCount);
}

static void dump(FILE *out, const char *kind, const Slot *t) {
    int i;
    for (i = 0; i < SLOTS; i++)
        if (t[i].addr) fprintf(out, "sample %s %08lx %lu\n", kind, (unsigned long)t[i].addr, (unsigned long)t[i].n);
}

extern long g_rawFrame; /* main.c: the game's frame */

void DcSample_Frame(void) {
    static int abs = -1;
    if (!sState || sState == 3) return;
    if (abs < 0) abs = getenv("RH_SAMPLE_ABS") && atoi(getenv("RH_SAMPLE_ABS"));
    sFrame = abs ? g_rawFrame : sFrame + 1;
    if (sState == 1 && sFrame >= sFirst) {
        sState = 2;
        /* tells the Flycast of port/dc/docker/flycast-cache to count cache misses by
         * address */
        if (getenv("RH_MISSMAP")) *(volatile u32 *)0xFF10001C = 1;
    }
    sOn = sParity < 0 || (sFrame & 1) == sParity;
    if (sParity >= 0 && sWhen) {
        const u8 *w = hw_main_ram + (sWhen & (HW_MAIN_RAM_SIZE - 1) & ~3u);
        sOn = ((w[0] | w[1] | w[2] | w[3]) != 0) == sParity;
    }
    if (sState == 2) { /* KOS borrows TMU1 for short busy waits (sound, threads), so set it again */
        timer_prime(TMU1, 4000, 1);
        timer_start(TMU1);
    }
    if (sState == 2 && sFrame >= sFirst + sCount) {
        sState = 3;
        if (getenv("RH_MISSMAP")) *(volatile u32 *)0xFF10001C = 2; /* and write them out */
        timer_stop(TMU1);
        timer_disable_ints(TMU1);
        {
            const char *path = getenv("RH_SAMPLE_OUT");
            FILE *out = path ? fopen(path, "w") : NULL;
            int i;
            if (path && !out) printf("[rhdc] cannot write %s: the samples go to the console\n", path);
            if (!out) out = stdout;
            fprintf(out, "sample begin %lu samples over %ld frames, %lu lost\n", (unsigned long)sTotal, sCount,
                    (unsigned long)sLost);
            dump(out, "pc", sPc);
            dump(out, "pr", sPr);
            for (i = 0; i < SLOTS; i++)
                if (sPair[i].pc && sPair[i].n > 1)
                    fprintf(out, "sample pair %08lx %08lx %lu\n", (unsigned long)sPair[i].pc,
                            (unsigned long)sPair[i].pr, (unsigned long)sPair[i].n);
            fprintf(out, "sample end\n");
            if (out != stdout) {
                fclose(out);
                printf("[rhdc] samples written to %s\n", path);
            }
        }
    }
}
