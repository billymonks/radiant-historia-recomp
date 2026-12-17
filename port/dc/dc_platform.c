/*
 * Dreamcast backend (KallistiOS) for port/include/port/platform.h. Without HW_GPU_EXTERNAL the
 * software renderers' screens are drawn as textured quads.
 */
#include <kos.h>
#include <stdlib.h>
#include <dc/sound/stream.h>
#include <stdio.h>
#include <string.h>

#include "port/platform.h"
#include "pvr_gpu.h"
#include "dc_sample.h"
#include "dc_hud.h"
#include "dc_flip.h"
#include "dc_vmu.h"
#include "dc_testcard.h"

/* The output size: 640x480, or 320x240 (the boot menu, or RH_240P=1). The latter is the tv
 * layout's own size and not interlaced on a television (240p). On a VGA box KallistiOS
 * doubles its lines. */
static int sOutW = 640, sOutH = 480;
static BOOL sVideoDone;

/* ------------------------------------------------------------------ video */

#ifndef HW_GPU_EXTERNAL
/* The software renderers' screens as textures. */
typedef struct DcTex {
    pvr_ptr_t vram;
    int texW, texH; /* power of two */
    int w, h;       /* the picture inside it */
    pvr_poly_hdr_t hdr[2]; /* opaque, translucent */
} DcTex;

static DcTex sTex[3]; /* top, bottom, tv */
#endif
static BOOL sLinear;
static int sShotPending;
static char sShotName[64];

#ifndef HW_GPU_EXTERNAL
static int pow2_at_least(int v)
{
    int p = 8;
    while (p < v) p <<= 1;
    return p;
}

static void tex_setup(DcTex *t, int w, int h)
{
    pvr_poly_cxt_t cxt;
    int list;
    if (t->vram && t->w == w && t->h == h) return;
    if (t->vram) pvr_mem_free(t->vram);
    t->texW = pow2_at_least(w);
    t->texH = pow2_at_least(h);
    t->w = w;
    t->h = h;
    t->vram = pvr_mem_malloc(t->texW * t->texH * 2);
    for (list = 0; list < 2; list++) {
        pvr_poly_cxt_txr(&cxt, list ? PVR_LIST_TR_POLY : PVR_LIST_OP_POLY,
                         PVR_TXRFMT_RGB565 | PVR_TXRFMT_NONTWIDDLED, t->texW, t->texH, t->vram,
                         sLinear ? PVR_FILTER_BILINEAR : PVR_FILTER_NONE);
        if (list) {
            cxt.blend.src = PVR_BLEND_SRCALPHA;
            cxt.blend.dst = PVR_BLEND_INVSRCALPHA;
            cxt.txr.env = PVR_TXRENV_MODULATEALPHA;
        }
        pvr_poly_compile(&t->hdr[list], &cxt);
    }
}

static inline u32 bgr555_to_rgb565(u32 p)
{
    u32 g = (p >> 5) & 31;
    return ((p & 31) << 11) | (g << 6) | ((g >> 4) << 5) | ((p >> 10) & 31);
}

/* Converts BGR555 rows (bit 15 ignored) to RGB565 texture rows, two pixels per 32-bit write
 * to VRAM. */
static void tex_upload(DcTex *t, const u16 *src)
{
    int x, y;
    for (y = 0; y < t->h; y++) {
        const u16 *s = src + y * t->w;
        volatile u32 *d = (volatile u32 *)t->vram + y * (t->texW / 2);
        for (x = 0; x < t->w; x += 2) d[x / 2] = bgr555_to_rgb565(s[x]) | (bgr555_to_rgb565(s[x + 1]) << 16);
    }
}

static void quad(const DcTex *t, const CompositorRect *r, u8 alpha, int list)
{
    pvr_vertex_t v;
    float u1 = (float)t->w / t->texW, v1 = (float)t->h / t->texH;
    float x0 = (float)r->x, y0 = (float)r->y, x1 = (float)(r->x + r->w), y1 = (float)(r->y + r->h);
    pvr_prim((void *)&t->hdr[list], sizeof(pvr_poly_hdr_t));
    v.flags = PVR_CMD_VERTEX;
    v.z = 1.0f;
    v.argb = ((u32)alpha << 24) | 0xFFFFFF;
    v.oargb = 0;
    v.x = x0; v.y = y1; v.u = 0; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.x = x0; v.y = y0; v.u = 0; v.v = 0;
    pvr_prim(&v, sizeof v);
    v.x = x1; v.y = y1; v.u = u1; v.v = v1;
    pvr_prim(&v, sizeof v);
    v.flags = PVR_CMD_VERTEX_EOL;
    v.x = x1; v.y = y0; v.u = u1; v.v = 0;
    pvr_prim(&v, sizeof v);
}
#endif

BOOL DcVideo_Init(void)
{
    /* opaque, translucent (presorted, since the DS layers are drawn in order) and
     * punch-through */
    pvr_init_params_t params = {
        { PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16, PVR_BINSIZE_0, PVR_BINSIZE_16 },
        512 * 1024, 0, 0, 1, 3
    };
    /* the boot menu and the test card come before the game */
    if (sVideoDone) return TRUE;
    vid_set_mode(sOutH == 240 ? DM_320x240 : DM_640x480, PM_RGB565);
    if (pvr_init(&params) < 0) return FALSE;
    pvr_set_bg_color(0.0f, 0.0f, 0.0f);
    sVideoDone = TRUE;
    return TRUE;
}

/* The boot menu and the test card run at 640x480 before this. Their textures are lost with
 * the PowerVR's memory. */
void DcVideo_Set240p(void)
{
    if (sVideoDone) {
        pvr_wait_ready();
        pvr_shutdown();
        sVideoDone = FALSE;
    }
    sOutW = 320;
    sOutH = 240;
}

BOOL DcVideo_Is240p(void) { return sOutH == 240; }

BOOL Platform_Init(const PlatformConfig *cfg)
{
    sLinear = cfg->linearFilter;
    if (!DcVideo_Init()) return FALSE;
    DcFlip_Init();
#ifdef HW_GPU_EXTERNAL
    PvrGpu_Init();
#endif
    printf("[rhdc] video: %dx%d through the PowerVR\n", sOutW, sOutH);
    DcSample_Init();
    DcHud_Init();
    return TRUE;
}

/* Stops the sound and its thread before rh_main returns to the Dreamcast's menu. */
static void audio_stop(void);
void Platform_Shutdown(void) { audio_stop(); }

void Platform_GetOutputSize(int *w, int *h)
{
    *w = sOutW;
    *h = sOutH;
}

void Platform_SetWindowSize(int w, int h) { (void)w; (void)h; }
void Platform_SetFullscreen(BOOL fullscreen) { (void)fullscreen; }
BOOL Platform_IsFullscreen(void) { return TRUE; }
void Platform_SetTitle(const char *title) { (void)title; }

void Platform_Present(const u16 *top, const u16 *bottom, const u16 *tv, int tvW, int tvH,
                      const CompositorFrame *frame)
{
    int i, list;
    {
        /* RH_BURN_US=N wastes N microseconds every frame, to bring an emulator that does
         * not model cache misses closer to a console's speed. */
        static long burn = -1;
        if (burn < 0) burn = getenv("RH_BURN_US") ? atol(getenv("RH_BURN_US")) : 0;
        /* RH_STALL=EVERY,MS makes one frame in EVERY longer by MS milliseconds. */
        static long stallEvery = -1, stallMs, n;
        u64 ns;
        if (stallEvery < 0) {
            const char *e = getenv("RH_STALL");
            stallEvery = e ? atol(e) : 0;
            stallMs = e && strchr(e, ',') ? atol(strchr(e, ',') + 1) : 0;
        }
        ns = burn > 0 ? (u64)burn * 1000ull : 0;
        if (stallEvery > 0 && ++n % stallEvery == 0) ns += (u64)stallMs * 1000000ull;
        if (ns) {
            u64 until = timer_ns_gettime64() + ns;
            while (timer_ns_gettime64() < until) {}
        }
    }
    DcSample_Frame();
    DcHud_Frame();
#ifdef HW_GPU_EXTERNAL
    (void)top; (void)bottom; (void)tv; (void)tvW; (void)tvH; (void)i; (void)list;
    PvrGpu_Present(frame);
    DcFlip_Frame(gPvrOutcome);
#else
    BOOL used[3] = { FALSE, FALSE, FALSE };
    for (i = 0; i < frame->count; i++) {
        const CompositorView *v = &frame->views[i];
        int s = v->screen;
        if (used[s]) continue;
        if (s == PORT_SCREEN_TV) {
            if (!tv || tvW > 512 || tvH > 256) continue; /* no 640x480 tv screens on the Dreamcast */
            tex_setup(&sTex[s], tvW, tvH);
            tex_upload(&sTex[s], tv);
        } else {
            tex_setup(&sTex[s], PORT_SCREEN_W, PORT_SCREEN_H);
            tex_upload(&sTex[s], s == PORT_SCREEN_TOP ? top : bottom);
        }
        used[s] = TRUE;
    }
    pvr_wait_ready();
    pvr_scene_begin();
    for (list = 0; list < 2; list++) {
        pvr_list_begin(list ? PVR_LIST_TR_POLY : PVR_LIST_OP_POLY);
        for (i = 0; i < frame->count; i++) {
            const CompositorView *v = &frame->views[i];
            int translucent = v->alpha != 255;
            if (!used[v->screen] || translucent != list) continue;
            quad(&sTex[v->screen], &v->dst, v->alpha, list);
        }
        if (!list) DcHud_Draw();
        pvr_list_finish();
    }
    pvr_scene_finish();
#endif
    if (sShotPending && --sShotPending == 0) {
        /* port/dc/run_flycast.sh takes the screenshot when it sees this line */
        printf("[rhdc] SHOT %s\n", sShotName);
        fflush(stdout);
        /* hold the frame until the script has taken it */
        thd_sleep(1500);
    }
}

void Platform_RequestScreenshot(const char *path)
{
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    snprintf(sShotName, sizeof sShotName, "%s", base);
    sShotPending = 2; /* after the frame has been rendered */
}

/* ------------------------------------------------------------------ input */

#define TRIGGER_ON 128
#define STICK_ON 64

void Platform_PollInput(PortHostInput *in)
{
    static u32 prevButtons;
    static int prevTrig;
    maple_device_t *dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    cont_state_t *st = dev ? (cont_state_t *)maple_dev_status(dev) : NULL;
    u32 b = 0;
    int lt = 0, rt = 0, jx = 0, jy = 0;
    memset(in, 0, sizeof *in);
    if (st) {
        b = st->buttons;
        lt = st->ltrig;
        rt = st->rtrig;
        jx = st->joyx;
        jy = st->joyy;
    }
    in->stickX = jx; /* for the field's analog movement (port/tv/system.c) */
    in->stickY = jy;
    if (b & CONT_A) in->keys |= PORT_KEY_A;
    if (b & CONT_B) in->keys |= PORT_KEY_B;
#ifdef PORT_XBOX_BUTTONS
    /* The game's X (camp) is on the top button, Y, and its Y (sword) on the left one, X;
     * the game's badges are relabelled to match (port/rt/xbox_buttons.c). In battle the
     * buttons go by their labels instead. */
    if (b & CONT_Y) in->keys |= gPortXYByLabel ? PORT_KEY_Y : PORT_KEY_X;
    if (b & CONT_X) in->keys |= gPortXYByLabel ? PORT_KEY_X : PORT_KEY_Y;
#else
    if (b & CONT_X) in->keys |= PORT_KEY_X;
    if (b & CONT_Y) in->keys |= PORT_KEY_Y;
#endif
    if (b & CONT_START) in->keys |= PORT_KEY_START;
    if ((b & CONT_DPAD_UP) || jy < -STICK_ON) in->keys |= PORT_KEY_UP;
    if ((b & CONT_DPAD_DOWN) || jy > STICK_ON) in->keys |= PORT_KEY_DOWN;
    if ((b & CONT_DPAD_LEFT) || jx < -STICK_ON) in->keys |= PORT_KEY_LEFT;
    if ((b & CONT_DPAD_RIGHT) || jx > STICK_ON) in->keys |= PORT_KEY_RIGHT;
    /* Both triggers: + X texture filtering, + B readout */
    if (lt >= TRIGGER_ON && rt >= TRIGGER_ON) {
        int fresh = (int)(b & ~prevButtons);
        in->keys &= (u16)~(PORT_KEY_X | PORT_KEY_Y | PORT_KEY_START | PORT_KEY_B);
        if (fresh & CONT_B) DcHud_Toggle();
#ifdef HW_GPU_EXTERNAL
        if (fresh & CONT_X) DcVmu_SetWorldFilter(PvrGpu_ToggleFilter());
#endif
    } else {
        if (lt >= TRIGGER_ON) in->keys |= PORT_KEY_L;
        if (rt >= TRIGGER_ON) in->keys |= PORT_KEY_R;
    }
    prevButtons = b;
    prevTrig = lt + rt;
    (void)prevTrig;
}

/* ------------------------------------------------------------------ audio */

#define RING_FRAMES 16384 /* stereo frames, a power of two */
/* 2048 samples per channel, refilled in halves (31 to 62 ms of delay). Half that is too short for
 * the feeding thread's 10 ms ticks. */
#define STREAM_BYTES 4096

static u32 sRing[RING_FRAMES];
static volatile u32 sRingWrite, sRingRead;
static snd_stream_hnd_t sStream = SND_STREAM_INVALID;
static u32 sOut[STREAM_BYTES / 4] __attribute__((aligned(32)));

u32 gDcAudioPad; /* samples of silence sent because the ring was empty (readout) */
u32 gDcAudioLate; /* feeds of the stream more than 24 ms after the last (readout) */
u32 gDcAudioPollMaxMs; /* longest time between two feeds (readout) */
u32 gDcAudioJumps; /* feeds with a step of more than 6000 between two samples (readout) */

/* RH_AUDLOG=1 checks what the AICA is given and logs, from the game's thread, jumps between
 * two samples, silence for an empty ring, and feeds later than the AICA's half loop, which
 * repeat old sound. */
static int sAudLog = -1;
#define AUDEV 64
static struct { char kind; u32 ms, a, b; } sAudEv[AUDEV];
static volatile u32 sAudEvW, sAudEvR;
static s16 sAudPrev[2];
static void aud_event(char kind, u32 a, u32 b)
{
    u32 w = sAudEvW;
    if (w - sAudEvR >= AUDEV) return;
    sAudEv[w % AUDEV].kind = kind;
    sAudEv[w % AUDEV].ms = (u32)(timer_ns_gettime64() / 1000000u);
    sAudEv[w % AUDEV].a = a;
    sAudEv[w % AUDEV].b = b;
    sAudEvW = w + 1;
}
static void aud_print(void)
{
    while (sAudEvR != sAudEvW) {
        u32 r = sAudEvR % AUDEV;
        printf("[rhdc] aud %c %lu ms %lu %lu q %d\n", sAudEv[r].kind, (unsigned long)sAudEv[r].ms,
               (unsigned long)sAudEv[r].a, (unsigned long)sAudEv[r].b, (int)(sRingWrite - sRingRead));
        sAudEvR++;
    }
}

static void *stream_cb(snd_stream_hnd_t hnd, int bytes, int *got)
{
    u32 want = (u32)bytes / 4, r = sRingRead, avail = sRingWrite - r, n, i;
    (void)hnd;
    if (want > STREAM_BYTES / 4) want = STREAM_BYTES / 4;
    n = avail < want ? avail : want;
    for (i = 0; i < n; i++) sOut[i] = sRing[(r + i) & (RING_FRAMES - 1)];
    gDcAudioPad += want - n;
    {
        u32 k, at = 0, big = 0;
        if (n < want && sAudLog > 0) aud_event('S', want - n, n);
        for (k = 0; k < n; k++) {
            s16 l = (s16)(sOut[k] & 0xFFFF), rr = (s16)(sOut[k] >> 16);
            int d0 = l - sAudPrev[0], d1 = rr - sAudPrev[1];
            if (d0 < 0) d0 = -d0;
            if (d1 < 0) d1 = -d1;
            if (d0 > (int)big) { big = (u32)d0; at = k; }
            if (d1 > (int)big) { big = (u32)d1; at = k; }
            sAudPrev[0] = l;
            sAudPrev[1] = rr;
        }
        if (big > 6000) {
            gDcAudioJumps++;
            if (sAudLog > 0) aud_event('J', big, at);
        }
        if (n < want) sAudPrev[0] = sAudPrev[1] = 0;
    }
    for (; i < want; i++) sOut[i] = 0;
    sRingRead = r + n;
    *got = (int)(want * 4);
    return sOut;
}

/* Feeds the stream every 10 ms, above the game's priority, so a long frame doesn't repeat old
 * sound. */
static BOOL sAudioThread;
static kthread_t *sAudioThd;
static volatile BOOL sAudioStop;
static void *audio_thread(void *arg)
{
    (void)arg;
    u64 last = timer_ns_gettime64();
    while (!sAudioStop) {
        u64 now;
        snd_stream_poll(sStream);
        now = timer_ns_gettime64();
        if ((now - last) / 1000000u > gDcAudioPollMaxMs) gDcAudioPollMaxMs = (u32)((now - last) / 1000000u);
        if (now - last > 24000000u) {
            gDcAudioLate++;
            if (sAudLog > 0) aud_event('L', (u32)((now - last) / 1000000u), 0);
        }
        last = now;
        thd_sleep(8);
    }
    return NULL;
}

static void audio_stop(void)
{
    if (sAudioThd) {
        sAudioStop = TRUE;
        thd_join(sAudioThd, NULL);
        sAudioThd = NULL;
    }
    sAudioThread = FALSE;
    if (sStream != SND_STREAM_INVALID) {
        snd_stream_stop(sStream);
        snd_stream_destroy(sStream);
        sStream = SND_STREAM_INVALID;
    }
}

/* The DS mixes at 32768 Hz, which the AICA can play as it is. */
#define AUDIO_RATE 32768

int Platform_AudioOpen(int rate)
{
    (void)rate;
    sAudLog = getenv("RH_AUDLOG") ? atoi(getenv("RH_AUDLOG")) : 0;
    if (snd_stream_init() < 0) return 0;
    sStream = snd_stream_alloc(stream_cb, STREAM_BYTES);
    if (sStream == SND_STREAM_INVALID) return 0;
    snd_stream_start(sStream, AUDIO_RATE, 1);
    {
        kthread_t *t = thd_create(0, audio_thread, NULL);
        if (t) {
            sAudioThd = t;
            thd_set_prio(t, PRIO_DEFAULT - 1);
            thd_set_label(t, "audio");
            sAudioThread = TRUE;
        }
    }
    return AUDIO_RATE;
}

void Platform_AudioQueue(const s16 *samples, int frames)
{
    /* copied in one or two pieces around the ring's end */
    u32 w = sRingWrite, room = RING_FRAMES - (w - sRingRead), n = (u32)frames < room ? (u32)frames : room;
    u32 at = w & (RING_FRAMES - 1), first = RING_FRAMES - at;
    if (first > n) first = n;
    memcpy(&sRing[at], samples, first * 4);
    memcpy(sRing, samples + first * 2, (n - first) * 4);
    sRingWrite = w + n;
    if (sStream != SND_STREAM_INVALID && !sAudioThread) snd_stream_poll(sStream);
    if (sAudLog > 0) aud_print();
}

int Platform_AudioQueuedFrames(void) { return (int)(sRingWrite - sRingRead); }

/* ------------------------------------------------------------------ clock */

u64 Platform_TicksNs(void) { return timer_ns_gettime64(); }

BOOL Platform_PictureRoom(void) { return pvr_check_ready() == 0; }

void Platform_BeforePace(void)
{
#ifdef HW_GPU_EXTERNAL
    PvrGpu_Ahead();
#endif
}

void Platform_SleepNs(u64 ns)
{
    if (ns >= 2000000ull) thd_sleep((unsigned)(ns / 1000000ull));
}
