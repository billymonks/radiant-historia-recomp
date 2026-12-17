/*
 * Decides at which refresh each picture is shown.
 *
 * KallistiOS shows a picture as soon as it is drawn, which takes 30 to 40 ms, sometimes more than
 * two refreshes and sometimes less, so camera motion stutters. Here each picture waits until
 * gDcFlipDelay refreshes after its frame began. The delay goes up when two pictures in two seconds
 * need more, and down after ten seconds without.
 *
 * KallistiOS has no call for this, so flip_vblank replaces its V-blank handler (pvr_irq.c, KOS
 * 2.2).
 */
#include <kos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <dc/pvr.h>
#include <dc/vblank.h>
#include "kernel/arch/dreamcast/hardware/pvr/pvr_internal.h" /* pvr_state, pvr_vblank_handler */

#include "port/platform.h"
#include "port/port.h"
#include "dc_flip.h"

#define DELAY_MIN 1
#define DELAY_MAX 3 /* three refreshes are 50 ms; slower frames cannot be evened out */
#define RAISE_WITHIN 120 /* refreshes within which two pictures must need more to raise the delay */
#define LOWER_AFTER 600 /* refreshes without need after which it is lowered */
#define MARGIN_US 1500 /* spare time before a refresh required for a lower delay */

u8 gDcFlipDelay = 2;
u32 gDcFlipLate;

/* The refreshes: their count, the time of the last, and their period averaged over about
 * sixteen. */
static volatile u32 sCount;
static volatile u64 sLastNs, sPeriod;

typedef struct Pic {
    u32 flip; /* KallistiOS's count of shown pictures once this one is */
    u32 turn; /* the refresh its frame began at */
    u32 sentUs; /* from that refresh to the end of its hand-over */
    BOOL timed, ready;
    /* RH_FLIPLOG */
    u32 frame, sentAt, readyAt, shownAt;
    BOOL new3d;
} Pic;
#define PICS 8
static Pic sPic[PICS];
static volatile u32 sHead, sTail;
static int sGate = 1; /* RH_FLIPGATE=0: show pictures as soon as they are ready */

/* RH_FLIPLOG=FRAME[,N] records N pictures (default 1,000) from frame FRAME on: the frame each
 * was made in, the refreshes it was handed over, ready and shown at, and whether its 3D was new
 * (tools/dc_flips.py). Printed at the end, since printing takes time. */
static long sLogFrom = -1;
static u32 sLogMax, sLogN, sFrame, sLogFrames;
static Pic *sLog;
static char *sLogOut, *sLogMs;
static u64 sFrameNs;

/* Adapts the delay to a picture that needed `need` refreshes from its frame's start, or
 * `easy` with some margin. */
static void delay_learn(u32 need, u32 easy)
{
    static u32 window, most, over, overAt;
    if (need > gDcFlipDelay) {
        if (over && sCount - overAt < RAISE_WITHIN) {
            gDcFlipDelay = (u8)(need > DELAY_MAX ? DELAY_MAX : need);
            over = 0;
        } else {
            over = 1;
            overAt = sCount;
        }
        window = sCount;
        most = 0;
        return;
    }
    if (easy > most) most = easy;
    if (sCount - window >= LOWER_AFTER) {
        if (most && most < gDcFlipDelay) gDcFlipDelay = (u8)(most < DELAY_MIN ? DELAY_MIN : most);
        window = sCount;
        most = 0;
    }
}

static void flip_vblank(uint32 code, void *data)
{
    u64 now = timer_ns_gettime64(), d = now - sLastNs;
    if (sLastNs && d > 10000000ull && d < 30000000ull)
        sPeriod = sPeriod ? sPeriod + (s64)(d - sPeriod) / 16 : d;
    sLastNs = now;
    sCount++;
    if (sHead != sTail && pvr_state.render_completed) {
        Pic *p = &sPic[sHead % PICS];
        if (pvr_state.frame_count + 1 == p->flip) {
            if (!p->ready) {
                p->ready = TRUE;
                p->readyAt = sCount;
                if (p->timed) {
                    /* judged by its own time: it may have been ready late only because the
                     * picture before it was held */
                    u32 us = p->sentUs + (u32)pvr_state.rnd_last_len / 1000u, per = (u32)sPeriod / 1000u;
                    if ((s32)(sCount - (p->turn + gDcFlipDelay)) > 0) gDcFlipLate++;
                    if (per) delay_learn(us / per + 1, (us + MARGIN_US) / per + 1);
                }
            }
            if (sGate && p->timed && (s32)(sCount - (p->turn + gDcFlipDelay)) < 0) {
                pvr_state.vbl_count++; /* all that KallistiOS's handler does when there is nothing to show */
                return;
            }
            p->shownAt = sCount;
            if (sLog && sLogN < sLogMax && p->frame) sLog[sLogN++] = *p;
            sHead++;
        }
    }
    pvr_vblank_handler(code, data);
}

void DcFlip_Sent(BOOL new3d)
{
    Pic *p;
    u32 turn = 0;
    int flags = irq_disable();
    if (sTail - sHead >= PICS) sHead = sTail; /* KallistiOS holds at most two */
    p = &sPic[sTail % PICS];
    memset(p, 0, sizeof *p);
    /* this picture is the last of those on their way: sent, being drawn, drawn */
    p->flip = pvr_state.frame_count + (pvr_state.ta_busy != 0) + (pvr_state.render_busy != 0) +
              (pvr_state.render_completed != 0);
    p->timed = Port_PictureTurn(&turn);
    p->turn = turn;
    p->sentUs = (sCount - turn) * ((u32)sPeriod / 1000u) + (u32)(timer_ns_gettime64() - sLastNs) / 1000u;
    p->frame = sFrame >= (u32)sLogFrom ? sFrame - (u32)sLogFrom + 1 : 0;
    p->sentAt = sCount;
    p->new3d = new3d;
    sTail++;
    irq_restore(flags);
}

void DcFlip_Frame(char outcome)
{
    if (!sLog) return;
    if (sFrame >= (u32)sLogFrom && sLogFrames < sLogMax * 3) {
        u64 now = timer_ns_gettime64();
        u32 ms = (u32)((now - sFrameNs) / 1000000u);
        sLogOut[sLogFrames] = outcome ? outcome : '?';
        sLogMs[sLogFrames++] = (char)('a' + (ms > 25 ? 25 : ms));
    }
    sFrameNs = timer_ns_gettime64();
    sFrame++;
    if (sLogN >= sLogMax) {
        u32 i;
        for (i = 0; i < sLogN; i++)
            printf("[rhdc] pic %lu sent %lu us %lu ready %lu shown %lu 3d %d\n", (unsigned long)sLog[i].frame,
                   (unsigned long)sLog[i].sentAt, (unsigned long)sLog[i].sentUs, (unsigned long)sLog[i].readyAt,
                   (unsigned long)sLog[i].shownAt, sLog[i].new3d);
        for (i = 0; i < sLogFrames; i += 100) {
            printf("[rhdc] frames %4lu out: %.100s\n", (unsigned long)i, sLogOut + i);
            printf("[rhdc] frames %4lu len: %.100s\n", (unsigned long)i, sLogMs + i);
        }
        printf("[rhdc] flip delay %u, late %lu\n", gDcFlipDelay, (unsigned long)gDcFlipLate);
        fflush(stdout);
        free(sLog);
        sLog = NULL;
    }
}

void DcFlip_Init(void)
{
    const char *e = getenv("RH_FLIPLOG");
    vblank_handler_remove(pvr_state.vbl_handle);
    pvr_state.vbl_handle = vblank_handler_add(flip_vblank, NULL); /* pvr_shutdown removes it */
    sHead = sTail = 0;
    if (getenv("RH_FLIPGATE")) sGate = atoi(getenv("RH_FLIPGATE"));
    if (e && !sLog) {
        const char *n = strchr(e, ',');
        sLogFrom = atol(e);
        sLogMax = n && atol(n + 1) > 0 ? (u32)atol(n + 1) : 1000;
        sLog = calloc(sLogMax, sizeof *sLog);
        sLogOut = calloc(sLogMax * 3 + 101, 1);
        sLogMs = calloc(sLogMax * 3 + 101, 1);
        if (!sLogOut || !sLogMs) sLog = NULL;
    }
}

BOOL Platform_DisplayClock(u32 *count, u64 *lastNs, u64 *periodNs)
{
    int flags = irq_disable();
    *count = sCount;
    *lastNs = sLastNs;
    *periodNs = sPeriod;
    irq_restore(flags);
    /* only trusted if measured as 60 Hz (59.94 on a television, 60 on VGA); otherwise the
     * clock is used */
    return *periodNs > 16000000ull && *periodNs < 17400000ull && *count > 32;
}
