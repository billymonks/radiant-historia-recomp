/*
 * On-screen readout of what a frame costs on the console. docs/dreamcast.md ("Measuring") explains
 * the figures.
 *
 * RH_HUD=1 or both triggers + B shows it. A second press times the two CPUs separately (RH_HUD=2,
 * costs about 1 ms), a third hides it. RH_HUD_LOG=1 prints the lines to the console, 2 adds
 * details.
 *
 * Only one line of the text is updated per frame.
 */
#include <kos.h>
#include <dc/pvr.h>
#include <dc/sq.h>
#include <dc/minifont.h>
#include <dc/perfctr.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "port/platform.h"
#include "dc_testcard.h"
#include "pvr_gpu.h"
#include "dc_hud.h"
#include "dc_flip.h"
#ifdef RT_DIRECT9
extern u32 rt_mmu_faults; /* dc_mmu.c */
#define MMU_FAULTS rt_mmu_faults
#else
#define MMU_FAULTS 0
#endif

#define WINDOW 60
#define TEX_W 512
#define TEX_H 128
#define LINES 8
#define LINE_H 16
#define COLS (TEX_W / 8)
#define POS_X 32.0f
#define POS_Y 24.0f

extern u64 g_prof[4];     /* sched.c: ns in the ARM9, the ARM7, the 2D and the 3D engines */
extern int g_profOn;
extern u64 g_hostNs[3];   /* main.c: present, input and sound, the DS frame */
extern u64 g_portPaceNs;  /* port.c: time waited for the next frame's turn */
extern u32 rt_interp_calls;
extern u32 rt_interp_seen[256]; /* interp.c: the functions met without a translation */
extern int rt_interp_nseen;
extern u64 hud_instrs(int cpu); /* sched.c */
#ifdef RT_ROM_STREAM
extern u32 boot_rom_misses;
extern u64 boot_rom_ns, boot_rom_max_ns;
#endif

extern u32 gDcAudioPad;    /* dc_platform.c: samples of silence sent to the AICA */
extern u32 gDcAudioLate;   /* dc_platform.c: stream fed more than 24 ms after the last time */
extern u32 g_audioCut;     /* main.c: samples dropped from the mixer's full ring */
extern u32 g_govHeld;      /* sched.c: lines the ARM9 was held in (the governor) */
extern u32 g_govServeGapMax; /* sched.c: longest wait for CRI ADX's server, in DS cycles */
extern void sound_stats(int *buffered, u32 *underflows);
extern u32 gDcAudioPollMaxMs, gDcAudioJumps; /* dc_platform.c */
extern u32 g_govServeGapEver;                /* sched.c */

/* The window's worst frame, split into the DS frame, the ARM9's instructions, the disc, the
 * hand-overs and the draw. */
typedef struct {
    u64 ds, instrs, rom, hand, draw;
} FrameParts;
static FrameParts sPartsLast, sWorst;
static u32 sSilenceBase, sDropBase, sHeldBase, sCutBase, sLateBase;

static void frame_parts(FrameParts *p) {
    p->ds = g_hostNs[2];
    p->instrs = hud_instrs(0);
#ifdef RT_ROM_STREAM
    p->rom = boot_rom_ns;
#else
    p->rom = 0;
#endif
    p->hand = gPvrTotals.ns2d + gPvrTotals.ns3d;
    p->draw = gPvrTotals.nsPresent;
}

static u32 silence_now(void) {
    int buffered;
    u32 under;
    sound_stats(&buffered, &under);
    return under + gDcAudioPad;
}

/* Sound faults since the readout was last switched off, or since boot. They are counted
 * while it is hidden too, so it can be switched on after a pop to see the cause. */
static struct {
    u32 silence, cut, late, dropped, jumps, texHeld, texAhead;
} sSince;
static u64 sEverLast, sEverFrameMax;
static void since_take(void) {
    sSince.silence = silence_now();
    sSince.cut = g_audioCut;
    sSince.late = gDcAudioLate;
    sSince.dropped = gPvrTotals.dropped;
    sSince.jumps = gDcAudioJumps;
    sSince.texHeld = gPvrTotals.texHeld;
    sSince.texAhead = gPvrTotals.texAhead;
    g_govServeGapEver = 0;
    gDcAudioPollMaxMs = 0;
    sEverFrameMax = 0;
}

static int sLevel; /* 0 off, 1 on, 2 with the CPUs timed apart */
static int sLog;
static pvr_ptr_t sTex;
static pvr_poly_hdr_t sHdr;
static u16 sLineBuf[TEX_W * LINE_H] __attribute__((aligned(32)));
static char sText[LINES][COLS + 1];
static int sDirty; /* lines left to upload, counted from line 0 */
static unsigned sSerial; /* DcHud_Serial */

/* The window being measured. */
static int sFrames;
static u64 sLast, sFrameMax, sWindowStart;
static u64 sRenderSum, sRenderMax;
static u8 sFrameMs[WINDOW]; /* RH_HUD_LOG=2: every frame's time, in ms */
/* RH_HUD_LOG=2: the parts of frames longer than the window's mean and of the others,
 * separately. At 30 pictures a second the game alternates between the two. */
#define PARTS 14
static const char *const kPart[PARTS] = { "arm9", "arm7", "2d", "3d", "present", "sound", "ds", "pvr2d", "pvr3d",
                                          "wait", "draw", "k9", "k7", "slices" };
extern u32 g_schedSlices;
static u64 sPartLast[PARTS], sPartSum[2][PARTS], sClassNs[2];
static int sClassN[2];
static u64 sMeanNs;
static u64 sLogNs; /* how long printing the last window took */

/* RH_HUD_LOG=2: frames over 45 ms, each with its own parts, up to four a window. */
#define SLOW_FRAMES 4
static u64 sSlow[SLOW_FRAMES][PARTS + 1];
static int sSlowN;

static void parts_frame(u64 ns) {
    u64 now[PARTS];
    int i, k = ns > sMeanNs;
    for (i = 0; i < 4; i++) now[i] = g_prof[i];
    for (i = 0; i < 3; i++) now[4 + i] = g_hostNs[i];
    now[7] = gPvrTotals.ns2d;
    now[8] = gPvrTotals.ns3d;
    now[9] = gPvrTotals.nsWait;
    now[10] = gPvrTotals.nsPresent;
    now[11] = hud_instrs(0) * 1000; /* thousands of ARM9 and ARM7 instructions */
    now[12] = hud_instrs(1) * 1000;
    now[13] = (u64)g_schedSlices * 1000000; /* turns of the two CPUs */
    if (ns > 45000000 && sSlowN < SLOW_FRAMES) {
        for (i = 0; i < PARTS; i++) sSlow[sSlowN][i] = now[i] - sPartLast[i];
        sSlow[sSlowN++][PARTS] = ns;
    }
    for (i = 0; i < PARTS; i++) {
        sPartSum[k][i] += now[i] - sPartLast[i];
        sPartLast[i] = now[i];
    }
    sClassNs[k] += ns;
    sClassN[k]++;
}

static void parts_print(void) {
    int i, k;
    for (k = 0; k < 2; k++) {
        if (!sClassN[k]) continue;
        printf("[hud] %s %d frames %.1f ms:", k ? "long" : "short", sClassN[k],
               (double)sClassNs[k] / 1e6 / sClassN[k]);
        for (i = 0; i < PARTS; i++) printf(" %s %.1f", kPart[i], (double)sPartSum[k][i] / 1e6 / sClassN[k]);
        printf("\n");
    }
    for (k = 0; k < sSlowN; k++) {
        printf("[hud] slow frame %.1f ms:", (double)sSlow[k][PARTS] / 1e6);
        for (i = 0; i < PARTS; i++) printf(" %s %.1f", kPart[i], (double)sSlow[k][i] / 1e6);
        printf("\n");
    }
    sSlowN = 0;
    memset(sPartSum, 0, sizeof sPartSum);
    memset(sClassNs, 0, sizeof sClassNs);
    memset(sClassN, 0, sizeof sClassN);
}
static struct {
    u64 prof[4], host[3], pace, wait, ns2d, ns3d, present, romNs;
    u32 polys, interp, rom, same;
} sBase;

/* The performance counter measures one event per window. */
static const perf_cntr_event_t kEvents[3] = { PMCR_PIPELINE_FREEZE_BY_ICACHE_MISS_MODE,
                                              PMCR_PIPELINE_FREEZE_BY_DCACHE_MISS_MODE,
                                              PMCR_PIPELINE_FREEZE_BY_BRANCH_MODE };
static int sEvent;
static float sStallMs[3] = { -1.0f, -1.0f, -1.0f };

void DcHud_Text(unsigned short *buf, int width, const char *str) {
    memset(buf, 0, (size_t)width * LINE_H * 2);
    minifont_draw_str(buf, (uint32)width, str);
}

static void base_take(void) {
    memcpy(sBase.prof, g_prof, sizeof sBase.prof);
    memcpy(sBase.host, g_hostNs, sizeof sBase.host);
    sBase.pace = g_portPaceNs;
    sBase.wait = gPvrTotals.nsWait;
    sBase.same = gPvrTotals.same;
    sBase.ns2d = gPvrTotals.ns2d;
    sBase.ns3d = gPvrTotals.ns3d;
    sBase.present = gPvrTotals.nsPresent;
    sBase.polys = gPvrTotals.polys3d;
    sBase.interp = rt_interp_calls;
    sSilenceBase = silence_now();
    sDropBase = gPvrTotals.dropped;
    sHeldBase = g_govHeld;
    g_govServeGapMax = 0;
    sCutBase = g_audioCut;
    sLateBase = gDcAudioLate;
    memset(&sWorst, 0, sizeof sWorst);
#ifdef RT_ROM_STREAM
    sBase.rom = boot_rom_misses;
    sBase.romNs = boot_rom_ns;
    boot_rom_max_ns = 0;
#endif
}

static void counter_next(void) {
    perf_cntr_clear(PRFC1);
    perf_cntr_start(PRFC1, kEvents[sEvent], PMCR_COUNT_CPU_CYCLES);
}

static void window_begin(u64 now) {
    sFrames = 0;
    sFrameMax = 0;
    sRenderSum = sRenderMax = 0;
    sWindowStart = now;
    base_take();
    counter_next();
}

static void show(int on) {
    sLevel = on;
    g_profOn = on == 2 || getenv("RH_PROF") != NULL;
    if (!on) {
        since_take();
        return;
    }
    if (!sTex) {
        pvr_poly_cxt_t cxt;
        int i;
        sTex = pvr_mem_malloc(TEX_W * TEX_H * 2);
        if (!sTex) {
            sLevel = 0;
            return;
        }
        memset(sLineBuf, 0, sizeof sLineBuf);
        for (i = 0; i < TEX_H / LINE_H; i++) sq_cpy((u8 *)sTex + i * sizeof sLineBuf, sLineBuf, sizeof sLineBuf);
        pvr_poly_cxt_txr(&cxt, PVR_LIST_OP_POLY, PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, TEX_W, TEX_H, sTex,
                         PVR_FILTER_NONE);
        cxt.gen.culling = PVR_CULLING_NONE;
        cxt.depth.comparison = PVR_DEPTHCMP_GEQUAL;
        pvr_poly_compile(&sHdr, &cxt);
    }
    snprintf(sText[0], sizeof sText[0], "measuring...");
    sDirty = 1;
    sLast = 0;
}

void DcHud_Init(void) {
    const char *e = getenv("RH_HUD");
    sLog = getenv("RH_HUD_LOG") ? atoi(getenv("RH_HUD_LOG")) : 0;
    if (e || sLog) show(e && atoi(e) >= 2 ? 2 : 1);
}

void DcHud_Toggle(void) {
    show((sLevel + 1) % 3);
    sSerial++;
}

unsigned DcHud_Serial(void) { return sSerial; }

static double ms(u64 ns) {
    return (double)ns / 1e6 / WINDOW;
}

static void window_end(u64 now) {
    u64 total = now - sWindowStart;
    u64 pace = g_portPaceNs - sBase.pace, wait = gPvrTotals.nsWait - sBase.wait;
    u64 work = total > pace + wait ? total - pace - wait : 0;
    int i, n = 0;

    sStallMs[sEvent] = (float)((double)perf_cntr_count(PRFC1) * 5.0 / 1e6 / WINDOW);
    sEvent = (sEvent + 1) % 3;

    snprintf(sText[n++], COLS + 1, "fps %.1f  work %.1f worst %.1f ms  idle %.1f  gpu wait %.1f",
             WINDOW * 1e9 / (double)total, ms(work), (double)sFrameMax / 1e6, ms(pace), ms(wait));
    snprintf(sText[n++], COLS + 1, "hand-over 2d %.1f 3d %.1f  draw %.1f  audio out %.1f ms",
             ms(gPvrTotals.ns2d - sBase.ns2d), ms(gPvrTotals.ns3d - sBase.ns3d),
             ms(gPvrTotals.nsPresent - sBase.present), ms(g_hostNs[1] - sBase.host[1]));
    if (sLevel == 2)
        snprintf(sText[n++], COLS + 1, "arm9 %.1f  arm7 %.1f ms (timed: adds to both)",
                 ms(g_prof[0] - sBase.prof[0]), ms(g_prof[1] - sBase.prof[1]));
    snprintf(sText[n++], COLS + 1, "pvr render %.1f worst %.1f ms  3d polys %u  same %u  flip %u/%u",
             ms(sRenderSum), (double)sRenderMax / 1e6,
             (unsigned)((gPvrTotals.polys3d - sBase.polys) / WINDOW), (unsigned)(gPvrTotals.same - sBase.same),
             gDcFlipDelay, (unsigned)gDcFlipLate);
    snprintf(sText[n++], COLS + 1, "stall ms: icache %.1f  dcache %.1f  branch %.1f  flt %u", sStallMs[0],
             sStallMs[1], sStallMs[2], (unsigned)MMU_FAULTS);
    {
        unsigned reads = 0;
        double readMs = 0.0, readMax = 0.0;
#ifdef RT_ROM_STREAM
        reads = boot_rom_misses - sBase.rom;
        readMs = (double)(boot_rom_ns - sBase.romNs) / 1e6;
        readMax = (double)boot_rom_max_ns / 1e6;
#endif
        snprintf(sText[n++], COLS + 1, "disc %u reads %.0f ms worst %.0f  interp %u  ram %luK vram %luK", reads,
                 readMs, readMax, (unsigned)(rt_interp_calls - sBase.interp),
                 (unsigned long)((0x8D000000u - (u32)(uintptr_t)sbrk(0)) / 1024),
                 (unsigned long)(pvr_mem_available() / 1024));
    }
    snprintf(sText[n++], COLS + 1, "worst frame: ds %.1f ms  arm9 %uK  disc %.0f  hand-over %.1f  draw %.1f",
             (double)sWorst.ds / 1e6, (unsigned)(sWorst.instrs / 1000), (double)sWorst.rom / 1e6,
             (double)sWorst.hand / 1e6, (double)sWorst.draw / 1e6);
    /* Sound faults: samples of silence, samples cut (past RT_AUDIO_MIXER_MAX) and late feeds.
     * Then pictures dropped, lines the ARM9 was held in, and the longest wait for CRI ADX's
     * server in DS time; past about 100 ms the music drops out. */
    snprintf(sText[n++], COLS + 1, "silence %u cut %u late %u  dropped %u  held %u  music gap %u ms",
             (unsigned)(silence_now() - sSilenceBase), (unsigned)(g_audioCut - sCutBase),
             (unsigned)(gDcAudioLate - sLateBase), (unsigned)(gPvrTotals.dropped - sDropBase),
             (unsigned)(g_govHeld - sHeldBase), (unsigned)(g_govServeGapMax / 33514u));
    /* The functions interpreted since boot, five at a time, changing every second, newest
     * first. They can be added at the end of port/dc/coverage.txt as "9 ADDR", or "7 ADDR"
     * for those marked as the ARM7's. */
    {
        static int turn;
        if (!(rt_interp_nseen > 0 && (turn++ & 1)) && n < LINES)
            snprintf(sText[n++], COLS + 1, "since: s %u c %u l %u d %u gap %u poll %u frm %u jmp %u tex %u/%u",
                     (unsigned)(silence_now() - sSince.silence), (unsigned)(g_audioCut - sSince.cut),
                     (unsigned)(gDcAudioLate - sSince.late), (unsigned)(gPvrTotals.dropped - sSince.dropped),
                     (unsigned)(g_govServeGapEver / 33514u), (unsigned)gDcAudioPollMaxMs,
                     (unsigned)(sEverFrameMax / 1000000u), (unsigned)(gDcAudioJumps - sSince.jumps),
                     (unsigned)(gPvrTotals.texHeld - sSince.texHeld), (unsigned)(gPvrTotals.texAhead - sSince.texAhead));
    }
    if (rt_interp_nseen > 0 && n < LINES) {
        static int page;
        int k, pages = (rt_interp_nseen + 4) / 5, at;
        if (page >= pages) page = 0;
        at = snprintf(sText[n], COLS + 1, "untranslated %d/%d:", page * 5 + 1, rt_interp_nseen);
        for (k = rt_interp_nseen - 1 - page * 5; k >= 0 && k >= rt_interp_nseen - 5 - page * 5 && at <= COLS - 9; k--)
            at += snprintf(sText[n] + at, (size_t)(COLS + 1 - at), " %s%08lX", (rt_interp_seen[k] >> 31) ? "7:" : "",
                           (unsigned long)(rt_interp_seen[k] & 0x7FFFFFFFu));
        n++;
        page++;
    }
    for (i = n; i < LINES; i++) sText[i][0] = 0;
    sDirty = LINES;
    if (sLog)
        for (i = 0; i < n; i++) printf("[hud] %s\n", sText[i]);
    if (sLog >= 2) {
        /* The lines are printed before the next window starts (DcHud_Frame), so they are in
         * no window's time. Their own time is printed instead. */
        printf("[hud] log %.1f ms\n", (double)sLogNs / 1e6);
        printf("[hud] sent for: vram %u 3d %u views %u 2d %u\n", (unsigned)gPvrTotals.differ[0],
               (unsigned)gPvrTotals.differ[1], (unsigned)gPvrTotals.differ[2], (unsigned)gPvrTotals.differ[3]);
        printf("[hud] frames:");
        for (i = 0; i < WINDOW; i++) printf(" %d", sFrameMs[i]);
        printf("\n");
        parts_print();
        sMeanNs = total / WINDOW;
    }
}

void DcHud_Frame(void) {
    u64 now;
    pvr_stats_t st;
    now = timer_ns_gettime64();
    if (sEverLast && now - sEverLast > sEverFrameMax) sEverFrameMax = now - sEverLast;
    sEverLast = now;
    if (!sLevel) return;
    if (!sLast) {
        sLast = now;
        frame_parts(&sPartsLast);
        window_begin(now);
        return;
    }
    {
        FrameParts p;
        frame_parts(&p);
        if (now - sLast > sFrameMax) {
            sWorst.ds = p.ds - sPartsLast.ds;
            sWorst.instrs = p.instrs - sPartsLast.instrs;
            sWorst.rom = p.rom - sPartsLast.rom;
            sWorst.hand = p.hand - sPartsLast.hand;
            sWorst.draw = p.draw - sPartsLast.draw;
        }
        sPartsLast = p;
    }
    if (now - sLast > sFrameMax) sFrameMax = now - sLast;
    sFrameMs[sFrames] = (u8)((now - sLast) / 1000000 > 255 ? 255 : (now - sLast) / 1000000);
    if (sLog >= 2) parts_frame(now - sLast);
    sLast = now;
    if (pvr_get_stats(&st) == 0) {
        sRenderSum += st.rnd_last_time;
        if (st.rnd_last_time > sRenderMax) sRenderMax = st.rnd_last_time;
    }
    if (++sFrames >= WINDOW) {
        window_end(now);
        sLogNs = timer_ns_gettime64() - now;
        now += sLogNs; /* printing is not the game's time */
        sLast = now;
        window_begin(now);
    }
    if (sDirty) { /* one line a frame */
        int line = LINES - sDirty;
        DcHud_Text(sLineBuf, TEX_W, sText[line]);
        sq_cpy((u8 *)sTex + line * sizeof sLineBuf, sLineBuf, sizeof sLineBuf);
        sDirty--;
        sSerial++;
    }
}

void DcHud_Draw(void) {
    pvr_vertex_t v;
    /* half size in a 320x240 picture, since the text is 512 wide */
    const float s = DcVideo_Is240p() ? 0.5f : 1.0f, x0 = POS_X * s, y0 = POS_Y * s;
    float x1 = x0 + TEX_W * s, y1 = y0 + LINES * LINE_H * s, v1 = (float)(LINES * LINE_H) / TEX_H;
    if (!sLevel || !sTex) return;
    pvr_prim(&sHdr, sizeof sHdr);
    v.flags = PVR_CMD_VERTEX;
    v.z = 0.95f;
    v.argb = 0xFFFFFFFFu;
    v.oargb = 0;
    v.x = x0; v.y = y1; v.u = 0.0f; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.x = x0; v.y = y0; v.u = 0.0f; v.v = 0.0f;
    pvr_prim(&v, sizeof v);
    v.x = x1; v.y = y1; v.u = 1.0f; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.flags = PVR_CMD_VERTEX_EOL;
    v.x = x1; v.y = y0; v.u = 1.0f; v.v = 0.0f;
    pvr_prim(&v, sizeof v);
}
