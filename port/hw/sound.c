/*
 * DS sound unit (ARM7 0x04000400-0x0400051F): 16 channels, mixer, two capture units.
 *
 * One stereo sample every 1024 ARM7 cycles (32768 Hz), which is 512 ticks of the channel timers. No
 * interpolation, as on the DS. sound_pull() resamples the output to the host's rate.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hw.h"
#include "state.h"

#define SND_CHANNELS 16
#define SND_RATE 32768         /* nominal; the mixer really runs at HW_CLOCK_HZ / 1024 = 32728.5 Hz */
#define SND_MIX_CYCLES 1024u /* ARM7 cycles per output sample */
#define SND_MIX_TICKS 512u   /* channel timer ticks per output sample */
#define SND_RING 16384       /* stereo frames (0.5 s) */
/* sound_pull keeps about LAT_TARGET frames (60 ms) buffered: it consumes up to 0.5% faster
 * above the target (full at +LAT_SPAN) and up to 0.5% slower below it (full at empty), so
 * small differences between the emulated and the host audio clock never empty the ring. */
#ifndef SND_LAT_TARGET /* the Dreamcast's Makefile has its own */
#define SND_LAT_TARGET 2048
#endif
#ifndef SND_LAT_SPAN /* the Dreamcast's Makefile has its own */
#define SND_LAT_SPAN 4096
#endif

#define CNT_HOLD 0x00008000u
#define CNT_BUSY 0x80000000u

enum { FMT_PCM8, FMT_PCM16, FMT_ADPCM, FMT_PSG };
enum { REP_MANUAL, REP_LOOP, REP_ONESHOT };

typedef struct SndChannel {
    u32 cnt; /* SOUNDxCNT; bit 31 doubles as the busy flag */
    u32 sad;
    u16 tmr;
    u16 pnt;
    u32 len;

    BOOL active; /* playing */
    BOOL held;   /* one-shot ended with the hold bit: keeps outputting the last sample */
    int fmt;
    u32 src;       /* latched SAD */
    u32 pos;       /* sample index (ADPCM: excluding the header word) */
    u32 total;     /* samples in PNT+LEN */
    u32 loopStart; /* sample index of PNT */
    u32 timerAcc;  /* ticks since the last timer overflow */
    s32 sample;    /* current sample, s16 range */

    s32 adpcmPred, loopPred;
    int adpcmIndex, loopIndex;
    BOOL loopSaved;

    u32 psgPos;
    u32 lfsr;

    u32 cacheAddr, cacheWord;
    BOOL cacheValid;
} SndChannel;

typedef struct SndCapture {
    u8 cnt;
    u32 dad;
    u16 len;

    BOOL active;
    u32 dst, size, pos, timerAcc;
    u16 pending; /* PCM8: low byte waiting for its pair */
} SndCapture;

static SndChannel s_ch[SND_CHANNELS];
/* The channels playing or held, for the mixer. Recomputed after any of them starts, stops
 * or ends. */
static u32 s_live;
static BOOL s_liveDirty = TRUE;
static SndCapture s_cap[2];
static u16 s_soundcnt;
static u16 s_bias;
static u64 s_nextMix;

static s16 s_ring[SND_RING * 2];
static int s_ringHead, s_ringCount;
static u32 s_underflows; /* host samples padded with silence because the ring ran empty */
static u64 s_pullFrac; /* 32.32 position between s_pullPrev and the ring head */
static s32 s_pullPrev[2];

static const int k_divShift[4] = { 0, 1, 2, 4 };
static const int k_imaIndex[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static const u16 k_imaStep[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45,
    50, 55, 60, 66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230,
    253, 279, 307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442,
    11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
    32767
};

/* The per-sample steps, inlined into the mixer's loops. */
#ifdef __GNUC__
#define SND_INLINE static inline __attribute__((always_inline))
#else
#define SND_INLINE static __forceinline
#endif

/* An aligned word of host memory. */
#ifdef __GNUC__
typedef u32 __attribute__((may_alias, aligned(4))) snd_u32a;
#define SND_LD32(p) (*(const snd_u32a *)(const void *)(p))
#else
static u32 SND_LD32(const u8 *p)
{
    u32 v;
    memcpy(&v, p, 4);
    return v;
}
#endif

static u32 merge32(u32 reg, u32 val, u32 mask)
{
    return (reg & ~mask) | (val & mask);
}

/* ---- Channels ---- */

SND_INLINE u32 ch_fetch(SndChannel *c, u32 addr)
{
    addr &= ~3u;
    if (!c->cacheValid || c->cacheAddr != addr) {
        /* samples are normally in main RAM, read here as the ARM7's bus would; others go
         * through the bus */
        c->cacheWord = (addr >> 24) == 2 ? SND_LD32(hw_main_ram + (addr & 0x3FFFFC)) : hw_read32(HW_ARM7, addr);
        c->cacheAddr = addr;
        c->cacheValid = TRUE;
    }
    return c->cacheWord;
}

static void adpcm_step(SndChannel *c, int nib)
{
    int step = k_imaStep[c->adpcmIndex];
    s32 diff = step >> 3;
    if (nib & 1)
        diff += step >> 2;
    if (nib & 2)
        diff += step >> 1;
    if (nib & 4)
        diff += step;
    if (nib & 8) {
        c->adpcmPred -= diff;
        if (c->adpcmPred < -0x7FFF)
            c->adpcmPred = -0x7FFF;
    } else {
        c->adpcmPred += diff;
        if (c->adpcmPred > 0x7FFF)
            c->adpcmPred = 0x7FFF;
    }
    c->adpcmIndex += k_imaIndex[nib & 7];
    if (c->adpcmIndex < 0)
        c->adpcmIndex = 0;
    else if (c->adpcmIndex > 88)
        c->adpcmIndex = 88;
}

static s32 psg_square(const SndChannel *c)
{
    /* Duty N: low for 7-N steps, then high for N+1 steps. */
    u32 duty = (c->cnt >> 24) & 7;
    return c->psgPos >= 7 - duty ? 0x7FFF : -0x7FFF;
}

static s32 noise_step(SndChannel *c)
{
    if (c->lfsr & 1) {
        c->lfsr = (c->lfsr >> 1) ^ 0x6000;
        return -0x7FFF;
    }
    c->lfsr >>= 1;
    return 0x7FFF;
}

/* Decode the sample at c->pos (PCM formats). ADPCM must be fed in order. */
SND_INLINE void ch_load(SndChannel *c)
{
    u32 p = c->pos, a, w;
    switch (c->fmt) {
    case FMT_PCM8:
        a = c->src + p;
        w = ch_fetch(c, a);
        c->sample = (s32)(s8)(u8)(w >> ((a & 3) * 8)) * 256;
        break;
    case FMT_PCM16:
        a = c->src + p * 2;
        w = ch_fetch(c, a);
        c->sample = (s16)(u16)(w >> ((a & 2) * 8));
        break;
    case FMT_ADPCM: {
        int nib;
        if (p == c->loopStart && !c->loopSaved) {
            c->loopPred = c->adpcmPred;
            c->loopIndex = c->adpcmIndex;
            c->loopSaved = TRUE;
        }
        a = c->src + 4 + (p >> 1);
        w = ch_fetch(c, a);
        nib = (int)((w >> ((a & 3) * 8)) & 0xFF);
        nib = (p & 1) ? (nib >> 4) : (nib & 0xF);
        adpcm_step(c, nib);
        c->sample = c->adpcmPred;
        break;
    }
    default:
        break;
    }
}

static void ch_finish(SndChannel *c)
{
    s_liveDirty = TRUE;
    c->active = FALSE;
    c->cnt &= ~CNT_BUSY;
    if (c->cnt & CNT_HOLD) {
        c->held = TRUE;
    } else {
        c->held = FALSE;
        c->sample = 0;
    }
}

static BOOL ch_loops(const SndChannel *c)
{
    /* Manual mode (0) and the prohibited mode (3) are treated as looping. */
    return ((c->cnt >> 27) & 3) != REP_ONESHOT;
}

static void ch_start(SndChannel *c, int idx)
{
    u32 words = (u32)c->pnt + c->len;
    s_liveDirty = TRUE;
    c->active = TRUE;
    c->held = FALSE;
    c->fmt = (int)((c->cnt >> 29) & 3);
    c->src = c->sad & 0x07FFFFFCu;
    c->pos = 0;
    c->timerAcc = 0;
    c->sample = 0;
    c->cacheValid = FALSE;
    c->loopSaved = FALSE;
    switch (c->fmt) {
    case FMT_PCM8:
        c->total = words * 4;
        c->loopStart = (u32)c->pnt * 4;
        break;
    case FMT_PCM16:
        c->total = words * 2;
        c->loopStart = (u32)c->pnt * 2;
        break;
    case FMT_ADPCM: {
        /* Word 0 is the header: initial sample (bits 0-15) and step index (bits 16-22).
         * PNT counts the header word. */
        u32 h = hw_read32(HW_ARM7, c->src);
        c->adpcmPred = (s16)(u16)h;
        if (c->adpcmPred < -0x7FFF)
            c->adpcmPred = -0x7FFF;
        c->adpcmIndex = (int)((h >> 16) & 0x7F);
        if (c->adpcmIndex > 88)
            c->adpcmIndex = 88;
        c->total = words ? (words - 1) * 8 : 0;
        c->loopStart = c->pnt ? ((u32)c->pnt - 1) * 8 : 0;
        break;
    }
    default: /* PSG / noise */
        c->total = 0;
        c->loopStart = 0;
        c->psgPos = 0;
        c->lfsr = 0x7FFF;
        if (idx >= 14)
            c->sample = noise_step(c);
        else if (idx >= 8)
            c->sample = psg_square(c);
        return;
    }
    if (c->total == 0) {
        ch_finish(c);
        c->held = FALSE;
        c->sample = 0;
        return;
    }
    ch_load(c);
}

static void ch_stop(SndChannel *c)
{
    s_liveDirty = TRUE;
    c->active = FALSE;
    c->held = FALSE;
    c->sample = 0;
    c->cnt &= ~CNT_BUSY;
}

/* Advance a playing channel by n timer overflows. */
static void ch_advance(SndChannel *c, int idx, u32 n)
{
    if (c->fmt == FMT_PSG) {
        if (idx >= 14) {
            while (n--)
                c->sample = noise_step(c);
        } else if (idx >= 8) {
            c->psgPos = (c->psgPos + n) & 7;
            c->sample = psg_square(c);
        }
        return;
    }
    if (c->fmt == FMT_ADPCM) {
        while (n--) {
            c->pos++;
            if (c->pos >= c->total) {
                if (ch_loops(c) && c->loopStart < c->total) {
                    c->pos = c->loopStart;
                    if (c->loopSaved) {
                        c->adpcmPred = c->loopPred;
                        c->adpcmIndex = c->loopIndex;
                    }
                } else {
                    ch_finish(c);
                    return;
                }
            }
            ch_load(c);
        }
        return;
    }
    {
        u32 np = c->pos + n;
        if (np >= c->total) {
            if (ch_loops(c) && c->loopStart < c->total)
                np = c->loopStart + (np - c->total) % (c->total - c->loopStart);
            else {
                ch_finish(c);
                return;
            }
        }
        c->pos = np;
        ch_load(c);
    }
}

SND_INLINE void ch_tick(SndChannel *c, int idx)
{
    u32 period = 0x10000u - c->tmr;
    u32 n;
    c->timerAcc += SND_MIX_TICKS;
    if (c->timerAcc < period)
        return;
    if (c->timerAcc < 2 * period) { /* rates up to the mixer's: one step, no divide */
        c->timerAcc -= period;
        if (c->fmt != FMT_PSG && c->pos + 1 < c->total) { /* ch_advance by one, short of the end */
            c->pos++;
            ch_load(c);
            return;
        }
        n = 1;
    } else {
        n = c->timerAcc / period;
        c->timerAcc -= n * period;
    }
    ch_advance(c, idx, n);
}

/* ---- Capture ---- */

static void cap_start(SndCapture *cp)
{
    u32 words = cp->len ? cp->len : 1;
    cp->active = TRUE;
    cp->dst = cp->dad & 0x07FFFFFCu;
    cp->size = words * 4;
    cp->pos = 0;
    cp->timerAcc = 0;
    cp->pending = 0;
}

/* Capture k runs on the timer of channel 1 (k = 0) or channel 3 (k = 1). */
static void cap_tick(int k, s32 mixVal, s32 chVal)
{
    SndCapture *cp = &s_cap[k];
    u32 period = 0x10000u - s_ch[k ? 3 : 1].tmr;
    if (!cp->active)
        return;
    cp->timerAcc += SND_MIX_TICKS;
    while (cp->timerAcc >= period) {
        s32 v = (cp->cnt & 2) ? chVal : mixVal;
        cp->timerAcc -= period;
        if (cp->cnt & 8) { /* PCM8 */
            u8 b = (u8)((u32)v >> 8);
            if (cp->pos & 1)
                hw_write16(HW_ARM7, cp->dst + cp->pos - 1, (u16)(cp->pending | (b << 8)));
            else
                cp->pending = b;
            cp->pos++;
        } else {
            hw_write16(HW_ARM7, cp->dst + cp->pos, (u16)v);
            cp->pos += 2;
        }
        if (cp->pos >= cp->size) {
            if (cp->cnt & 4) { /* one-shot */
                cp->active = FALSE;
                cp->cnt &= (u8)~0x80;
                return;
            }
            cp->pos = 0;
        }
    }
}

/* ---- Mixer ---- */

static s32 clamp16(s64 v)
{
    return v > 0x7FFF ? 0x7FFF : v < -0x8000 ? -0x8000 : (s32)v;
}

/* Debug: RH_SNDRAW=FILE records the mix at its native 32768 Hz (stereo s16), before any
 * resampling or host-side rate control. */
static int s_rawInit;
static FILE *s_raw;

/* Debug: RH_MIXCAP=FIRST,LAST keeps the mix of those frames and prints it afterwards, for the
 * Dreamcast. "[rhdc] mix " lines hold 32 stereo samples in hex; "[rhdc] mixf FRAME START WORD"
 * gives each frame's first sample and a word from the caller of sound_mixcap_frame. */
static u32 *s_mixCap;
static int s_mixCapN, s_mixCapMax;
static long s_mixFirst = -1, s_mixLast;
static u32 (*s_mixMarks)[3];
static int s_mixMarkN;

void sound_mixcap_frame(long frame, u32 word)
{
    static int init;
    if (!init) {
        const char *c = getenv("RH_MIXCAP");
        init = 1;
        if (!c || sscanf(c, "%ld,%ld", &s_mixFirst, &s_mixLast) != 2 || s_mixLast < s_mixFirst) s_mixFirst = -1;
    }
    if (s_mixFirst < 0 || frame < s_mixFirst) return;
    if (!s_mixCap && frame <= s_mixLast && !s_mixMarks) {
        s_mixCapMax = (int)(s_mixLast - s_mixFirst + 2) * 600;
        s_mixCap = (u32 *)malloc((size_t)s_mixCapMax * 4);
        s_mixMarks = (u32 (*)[3])malloc((size_t)(s_mixLast - s_mixFirst + 2) * sizeof *s_mixMarks);
        if (!s_mixCap || !s_mixMarks) {
            s_mixFirst = -1;
            return;
        }
    }
    if (!s_mixCap) return;
    if (frame <= s_mixLast) {
        s_mixMarks[s_mixMarkN][0] = (u32)frame;
        s_mixMarks[s_mixMarkN][1] = (u32)s_mixCapN;
        s_mixMarks[s_mixMarkN][2] = word;
        s_mixMarkN++;
    } else {
        int k;
        u32 *cap = s_mixCap;
        s_mixCap = NULL;
        for (k = 0; k < s_mixMarkN; k++)
            printf("[rhdc] mixf %lu %lu %lu\n", (unsigned long)s_mixMarks[k][0], (unsigned long)s_mixMarks[k][1],
                   (unsigned long)s_mixMarks[k][2]);
        for (k = 0; k < s_mixCapN; k++)
            printf((k & 31) == 0 ? "[rhdc] mix %08lX" : (k & 31) == 31 || k == s_mixCapN - 1 ? " %08lX\n" : " %08lX",
                   (unsigned long)cap[k]);
        printf("[rhdc] mix end %d\n", s_mixCapN);
        free(cap);
        s_mixFirst = -1;
    }
}

static void ring_push(s16 l, s16 r)
{
    int w;
    if (s_mixCap && s_mixCapN < s_mixCapMax) s_mixCap[s_mixCapN++] = (u16)l | (u32)(u16)r << 16;
    {
        if (!s_rawInit) {
            const char *e = getenv("RH_SNDRAW");
            s_rawInit = 1;
            if (e) s_raw = fopen(e, "wb");
        }
        if (s_raw) {
            s16 lr[2];
            lr[0] = l;
            lr[1] = r;
            fwrite(lr, sizeof lr, 1, s_raw);
        }
    }
    if (s_ringCount == SND_RING) { /* full: drop the oldest frame */
        s_ringHead = (s_ringHead + 1) & (SND_RING - 1);
        s_ringCount--;
    }
    w = (s_ringHead + s_ringCount) & (SND_RING - 1);
    s_ring[w * 2] = l;
    s_ring[w * 2 + 1] = r;
    s_ringCount++;
}

/* Final stage: master volume (N/128/64), bias, 10-bit clip. Kept at 16-bit resolution
 * (6 extra fraction bits) and re-centered on the bias. */
static s16 master_out(s64 mix)
{
    s64 bias = (s64)(s_bias & 0x3FF) << 6;
    s64 v;
    if (!(s_soundcnt & 0x8000))
        return 0;
    v = ((mix * (s_soundcnt & 0x7F)) >> 15) + bias;
    if (v < 0)
        v = 0;
    else if (v > 0xFFFF)
        v = 0xFFFF;
    return (s16)clamp16(v - bias);
}

/* Separate volumes for music and sound effects (PC). The music is 16-bit PCM on channels 4 to 7,
 * which nothing else uses. The gains are 16.16. Left out on the Dreamcast (SND_GAINS 0). */
#ifndef SND_GAINS
#ifdef _arch_dreamcast
#define SND_GAINS 0
#else
#define SND_GAINS 1
#endif
#endif
#if SND_GAINS
static s32 s_musicGain = 65536, s_sfxGain = 65536;

void sound_set_gains(int musicPercent, int sfxPercent)
{
    /* percent squared: even steps to the ear */
    musicPercent = musicPercent < 0 ? 0 : musicPercent > 100 ? 100 : musicPercent;
    sfxPercent = sfxPercent < 0 ? 0 : sfxPercent > 100 ? 100 : sfxPercent;
    s_musicGain = musicPercent * musicPercent * 65536 / 10000;
    s_sfxGain = sfxPercent * sfxPercent * 65536 / 10000;
}

static BOOL is_music(int i, const SndChannel *c) { return i >= 4 && i <= 7 && c->fmt == FMT_PCM16; }
#endif

static void mix_one(void)
{
    s32 vol[SND_CHANNELS];
    s64 mixL = 0, mixR = 0, c1L = 0, c1R = 0, c3L = 0, c3R = 0, outL, outR;
    int i;

    /* Divider and volume: 16.11 fixed point. */
    for (i = 0; i < SND_CHANNELS; i++) {
        const SndChannel *c = &s_ch[i];
        if (c->active || c->held)
            vol[i] = ((c->sample * 16) >> k_divShift[(c->cnt >> 8) & 3]) * (s32)(c->cnt & 0x7F);
        else
            vol[i] = 0;
    }
#if SND_GAINS
    if (s_musicGain != 65536 || s_sfxGain != 65536)
        for (i = 0; i < SND_CHANNELS; i++)
            vol[i] = (s32)(((s64)vol[i] * (is_music(i, &s_ch[i]) ? s_musicGain : s_sfxGain)) >> 16);
#endif
    /* Capture add mode: channel 1 (3) is added to channel 0 (2) instead of output as such. */
    if ((s_cap[0].cnt & 0x81) == 0x81) {
        vol[0] += vol[1];
        vol[1] = 0;
    }
    if ((s_cap[1].cnt & 0x81) == 0x81) {
        vol[2] += vol[3];
        vol[3] = 0;
    }

    /* Panning (16.18), round down to 16.8, sum (20.8). */
    for (i = 0; i < SND_CHANNELS; i++) {
        s32 pan = (s32)((s_ch[i].cnt >> 16) & 0x7F);
        s64 l, r;
        if (!vol[i])
            continue;
        l = ((s64)vol[i] * (128 - pan)) >> 10;
        r = ((s64)vol[i] * pan) >> 10;
        if (i == 1) {
            c1L = l;
            c1R = r;
            if (s_soundcnt & 0x1000)
                continue;
        } else if (i == 3) {
            c3L = l;
            c3R = r;
            if (s_soundcnt & 0x2000)
                continue;
        }
        mixL += l;
        mixR += r;
    }

    switch ((s_soundcnt >> 8) & 3) {
    case 0: outL = mixL; break;
    case 1: outL = c1L; break;
    case 2: outL = c3L; break;
    default: outL = c1L + c3L; break;
    }
    switch ((s_soundcnt >> 10) & 3) {
    case 0: outR = mixR; break;
    case 1: outR = c1R; break;
    case 2: outR = c3R; break;
    default: outR = c1R + c3R; break;
    }
    ring_push(master_out(outL), master_out(outR));

    /* Capture sees the mixer before master volume, clipped to 16 bits. */
    cap_tick(0, clamp16(mixL >> 8), clamp16((s64)vol[0] >> 11));
    cap_tick(1, clamp16(mixR >> 8), clamp16((s64)vol[2] >> 11));

    for (i = 0; i < SND_CHANNELS; i++)
        if (s_ch[i].active)
            ch_tick(&s_ch[i], i);
}

/* Block mixing: the same sums as mix_one, a channel at a time over n samples. Only valid while
 * no capture unit runs and both outputs come from the mixer. */
#define SND_BLOCK 256

static struct {
    s32 sample, l, r;
    u32 cnt;
} s_mixc[SND_CHANNELS];

static BOOL mix_block_ok(void)
{
    return !((s_cap[0].cnt | s_cap[1].cnt) & 0x80) && !s_cap[0].active && !s_cap[1].active &&
           !(s_soundcnt & 0x0F00);
}

/* A channel's volume and panning for a sample, as in mix_one (16.11, then 16.8), in 32
 * bits. The panning multiplies the two halves of the volume separately, which gives the
 * same result as shifting the 64-bit product. */
SND_INLINE void ch_levels(u32 cnt, s32 sample, s32 *l, s32 *r)
{
    s32 pan = (s32)((cnt >> 16) & 0x7F);
    s32 vol = ((sample * 16) >> k_divShift[(cnt >> 8) & 3]) * (s32)(cnt & 0x7F);
    s32 hi = vol >> 10, lo = vol & 1023;
    *l = hi * (128 - pan) + ((lo * (128 - pan)) >> 10);
    *r = hi * pan + ((lo * pan) >> 10);
}

/* mix_block's loop for a 16-bit PCM or ADPCM channel that plays main RAM at the mixer's rate or
 * below, which is most of them. Separate functions so the compiler keeps the state in registers.
 * They stop before the channel's last sample and return the number done.
 *
 * MIX_LEVELS is ch_levels with one product a side. Sample x volume x panning fits in 30 bits, so
 * the shifts can be combined without changing the result. */
#if defined(__GNUC__)
#define SND_NOINLINE static __attribute__((noinline))
#else
#define SND_NOINLINE static
#endif
#define MIX_CONSTS \
    const u32 period = 0x10000u - c->tmr, cnt = c->cnt, src = c->src, total = c->total; \
    const s32 mr = (s32)(cnt & 0x7F) * (s32)((cnt >> 16) & 0x7F); \
    const s32 ml = (s32)(cnt & 0x7F) * (128 - (s32)((cnt >> 16) & 0x7F)); \
    const int sh = 6 + k_divShift[(cnt >> 8) & 3]; \
    u32 acc = c->timerAcc, pos = c->pos, cw = c->cacheWord, t; \
    u32 ca = c->cacheValid ? c->cacheAddr : 1u; /* 1: no word held (a word's address is even) */ \
    s32 smp = c->sample, l = s_mixc[i].l, r = s_mixc[i].r
#define MIX_LEVELS() \
    do { \
        l = (smp * ml) >> sh; \
        r = (smp * mr) >> sh; \
    } while (0)
#define MIX_WORD(wa) \
    do { \
        if (ca != (wa)) { \
            cw = SND_LD32(hw_main_ram + ((wa) & 0x3FFFFC)); \
            ca = (wa); \
        } \
    } while (0)
#define MIX_DONE \
    c->timerAcc = acc; \
    c->pos = pos; \
    if (ca != 1u) { \
        c->cacheAddr = ca; \
        c->cacheWord = cw; \
        c->cacheValid = TRUE; \
    } \
    c->sample = smp; \
    if (out) { \
        s_mixc[i].sample = smp; \
        s_mixc[i].l = l; \
        s_mixc[i].r = r; \
    }

#define ADPCM_NEXT() \
    do { \
        u32 a_, wa_; \
        int nib_, step_; \
        s32 diff_; \
        acc -= period; \
        pos++; \
        if (pos == loopStart && !c->loopSaved) { \
            c->loopPred = pred; \
            c->loopIndex = index; \
            c->loopSaved = TRUE; \
        } \
        a_ = src + 4 + (pos >> 1); \
        wa_ = a_ & ~3u; \
        MIX_WORD(wa_); \
        nib_ = (int)((cw >> ((a_ & 3) * 8)) & 0xFF); \
        nib_ = (pos & 1) ? (nib_ >> 4) : (nib_ & 0xF); \
        /* adpcm_step */ \
        step_ = k_imaStep[index]; \
        diff_ = step_ >> 3; \
        if (nib_ & 1) diff_ += step_ >> 2; \
        if (nib_ & 2) diff_ += step_ >> 1; \
        if (nib_ & 4) diff_ += step_; \
        if (nib_ & 8) { \
            pred -= diff_; \
            if (pred < -0x7FFF) pred = -0x7FFF; \
        } else { \
            pred += diff_; \
            if (pred > 0x7FFF) pred = 0x7FFF; \
        } \
        index += k_imaIndex[nib_ & 7]; \
        if (index < 0) index = 0; \
        else if (index > 88) index = 88; \
        smp = pred; \
    } while (0)

SND_NOINLINE u32 mix_adpcm(SndChannel *c, int i, u32 n, s32 *accL, s32 *accR, BOOL out)
{
    MIX_CONSTS;
    const u32 loopStart = c->loopStart;
    s32 pred = c->adpcmPred;
    int index = c->adpcmIndex;
    if (out) {
        if (smp != s_mixc[i].sample) MIX_LEVELS();
        for (t = 0; t < n && pos + 1 < total; t++) {
            accL[t] += l;
            accR[t] += r;
            acc += SND_MIX_TICKS;
            if (acc >= period) {
                ADPCM_NEXT();
                MIX_LEVELS();
            }
        }
    } else {
        for (t = 0; t < n && pos + 1 < total; t++) {
            acc += SND_MIX_TICKS;
            if (acc >= period) ADPCM_NEXT();
        }
    }
    MIX_DONE
    c->adpcmPred = pred;
    c->adpcmIndex = index;
    return t;
}

#define PCM16_NEXT() \
    do { \
        u32 a_, wa_; \
        acc -= period; \
        pos++; \
        a_ = src + pos * 2; \
        wa_ = a_ & ~3u; \
        MIX_WORD(wa_); \
        smp = (s16)(u16)(cw >> ((a_ & 2) * 8)); \
    } while (0)

SND_NOINLINE u32 mix_pcm16(SndChannel *c, int i, u32 n, s32 *accL, s32 *accR, BOOL out)
{
    MIX_CONSTS;
    if (out && period == SND_MIX_TICKS) {
        /* At the mixer's own rate (timer 0xFE00, the music) every output sample takes the next
         * input sample. The first comes from the held word, which can be older than memory. The
         * last one's word becomes the held word. */
        u32 m = total > pos + 1 ? total - 1 - pos : 0, a;
        if (m > n) m = n;
        if (smp != s_mixc[i].sample) MIX_LEVELS();
        t = 0;
        if (m) {
            accL[0] += l;
            accR[0] += r;
            acc += SND_MIX_TICKS;
            PCM16_NEXT();
            MIX_LEVELS();
            for (t = 1; t < m; t++) {
                accL[t] += l;
                accR[t] += r;
                pos++;
                a = src + pos * 2;
                smp = (s16)(u16)(SND_LD32(hw_main_ram + (a & 0x3FFFFC)) >> ((a & 2) * 8));
                MIX_LEVELS();
            }
            if (m > 1) {
                ca = (src + pos * 2) & ~3u;
                cw = SND_LD32(hw_main_ram + (ca & 0x3FFFFC));
            }
        }
    } else if (out) {
        if (smp != s_mixc[i].sample) MIX_LEVELS();
        for (t = 0; t < n && pos + 1 < total; t++) {
            accL[t] += l;
            accR[t] += r;
            acc += SND_MIX_TICKS;
            if (acc >= period) {
                PCM16_NEXT();
                MIX_LEVELS();
            }
        }
    } else {
        for (t = 0; t < n && pos + 1 < total; t++) {
            acc += SND_MIX_TICKS;
            if (acc >= period) PCM16_NEXT();
        }
    }
    MIX_DONE
    return t;
}

static void mix_block(u32 n)
{
    static s32 accL[SND_BLOCK], accR[SND_BLOCK];
#if SND_GAINS
    static s32 musL[SND_BLOCK], musR[SND_BLOCK];
    const BOOL split = s_musicGain != 65536 || s_sfxGain != 65536;
#endif
    u32 t;
    int i;
    for (t = 0; t < n; t++)
        accL[t] = accR[t] = 0;
#if SND_GAINS
    if (split)
        for (t = 0; t < n; t++)
            musL[t] = musR[t] = 0;
#endif
    if (s_liveDirty) {
        s_liveDirty = FALSE;
        s_live = 0;
        for (i = 0; i < SND_CHANNELS; i++)
            if (s_ch[i].active || s_ch[i].held) s_live |= 1u << i;
    }
    for (i = 0; s_live >> i; i++) {
        SndChannel *c = &s_ch[i];
#if SND_GAINS
        s32 *aL = accL, *aR = accR;
#else
#define aL accL
#define aR accR
#endif
        if (!(s_live >> i & 1)) continue;
        BOOL out = !((i == 1 && (s_soundcnt & 0x1000)) || (i == 3 && (s_soundcnt & 0x2000)));
#if SND_GAINS
        if (split && is_music(i, c)) {
            aL = musL;
            aR = musR;
        }
#endif
        if (s_mixc[i].cnt != c->cnt) {
            s_mixc[i].cnt = c->cnt;
            s_mixc[i].sample = c->sample + 1; /* recompute */
        }
        t = 0;
        if (c->active && c->tmr <= 0x10000u - SND_MIX_TICKS && (c->src >> 24) == 2) {
            if (c->fmt == FMT_PCM16) t = mix_pcm16(c, i, n, aL, aR, out);
            else if (c->fmt == FMT_ADPCM) t = mix_adpcm(c, i, n, aL, aR, out);
        }
        for (; t < n; t++) {
            if (!c->active && !c->held)
                break; /* silent from here on, and not ticking */
            if (out) {
                if (c->sample != s_mixc[i].sample) {
                    s_mixc[i].sample = c->sample;
                    ch_levels(c->cnt, c->sample, &s_mixc[i].l, &s_mixc[i].r);
                }
                aL[t] += s_mixc[i].l;
                aR[t] += s_mixc[i].r;
            }
            if (c->active)
                ch_tick(c, i);
        }
    }
#if !SND_GAINS
#undef aL
#undef aR
#endif
#if SND_GAINS
    if (split)
        for (t = 0; t < n; t++) {
            accL[t] = (s32)(((s64)accL[t] * s_sfxGain + (s64)musL[t] * s_musicGain) >> 16);
            accR[t] = (s32)(((s64)accR[t] * s_sfxGain + (s64)musR[t] * s_musicGain) >> 16);
        }
#endif
    /* master_out for each side, and into the ring. The master volume multiplies the two
     * halves of the sum separately, as in ch_levels. */
    if (s_rawInit && !s_raw && !s_mixCap && s_ringCount + (int)n <= SND_RING) {
        const s32 bias = (s32)(s_bias & 0x3FF) << 6, mv = (s32)(s_soundcnt & 0x7F);
        const BOOL on = (s_soundcnt & 0x8000) != 0;
        int w = (s_ringHead + s_ringCount) & (SND_RING - 1);
        for (t = 0; t < n; t++) {
            s32 vl = 0, vr = 0;
            if (on) {
                vl = (accL[t] >> 15) * mv + (((accL[t] & 32767) * mv) >> 15) + bias;
                vr = (accR[t] >> 15) * mv + (((accR[t] & 32767) * mv) >> 15) + bias;
                vl = (vl < 0 ? 0 : vl > 0xFFFF ? 0xFFFF : vl) - bias;
                vr = (vr < 0 ? 0 : vr > 0xFFFF ? 0xFFFF : vr) - bias;
                vl = vl > 0x7FFF ? 0x7FFF : vl < -0x8000 ? -0x8000 : vl;
                vr = vr > 0x7FFF ? 0x7FFF : vr < -0x8000 ? -0x8000 : vr;
            }
            s_ring[w * 2] = (s16)vl;
            s_ring[w * 2 + 1] = (s16)vr;
            w = (w + 1) & (SND_RING - 1);
        }
        s_ringCount += (int)n;
        return;
    }
    for (t = 0; t < n; t++)
        ring_push(master_out(accL[t]), master_out(accR[t]));
}

/* ---- Interface ---- */

void sound_reset(void)
{
    memset(s_ch, 0, sizeof(s_ch));
    s_liveDirty = TRUE;
    memset(s_cap, 0, sizeof(s_cap));
    s_soundcnt = 0;
    s_bias = 0x200; /* the boot firmware leaves the bias centered */
    s_nextMix = hw_now() + SND_MIX_CYCLES;
    memset(s_ring, 0, sizeof(s_ring));
    s_ringHead = 0;
    s_ringCount = 0;
    s_pullFrac = (u64)1 << 32;
    s_pullPrev[0] = s_pullPrev[1] = 0;
}

RT_HOTP BOOL sound_can_wait(void) { return mix_block_ok(); }

void sound_run(void)
{
    u64 now = hw_now();
    if (now + SND_MIX_CYCLES < s_nextMix) /* clock went backwards: resync */
        s_nextMix = now + SND_MIX_CYCLES;
    while (s_nextMix <= now) {
        if (mix_block_ok()) {
            u32 n = (u32)((now - s_nextMix) >> 10) + 1; /* SND_MIX_CYCLES apart */
            if (n > SND_BLOCK)
                n = SND_BLOCK;
            mix_block(n);
            s_nextMix += (u64)n * SND_MIX_CYCLES;
        } else {
            mix_one();
            s_nextMix += SND_MIX_CYCLES;
        }
    }
}

u32 sound_read32(u32 addr)
{
    u32 off = addr & 0xFFC;
    sound_run();
    if (off >= 0x400 && off < 0x500) {
        const SndChannel *c = &s_ch[(off - 0x400) >> 4];
        /* Only SOUNDxCNT is readable. */
        return (off & 0xC) == 0 ? c->cnt : 0;
    }
    switch (off) {
    case 0x500: return s_soundcnt;
    case 0x504: return s_bias;
    case 0x508: return (u32)s_cap[0].cnt | ((u32)s_cap[1].cnt << 8);
    case 0x510: return s_cap[0].dad;
    case 0x514: return s_cap[0].len;
    case 0x518: return s_cap[1].dad;
    case 0x51C: return s_cap[1].len;
    default: return 0;
    }
}

void sound_write32(u32 addr, u32 val, u32 mask)
{
    u32 off = addr & 0xFFC;
    sound_run();
    if (off >= 0x400 && off < 0x500) {
        int idx = (int)((off - 0x400) >> 4);
        SndChannel *c = &s_ch[idx];
        switch (off & 0xC) {
        case 0x0:
            c->cnt = merge32(c->cnt, val, mask) & 0xFF7F837Fu;
            if (mask & CNT_BUSY) {
                if (!(val & CNT_BUSY))
                    ch_stop(c);
                else if (!c->active)
                    ch_start(c, idx);
            }
            break;
        case 0x4:
            c->sad = merge32(c->sad, val, mask) & 0x07FFFFFCu;
            break;
        case 0x8: {
            u32 v = merge32((u32)c->tmr | ((u32)c->pnt << 16), val, mask);
            c->tmr = (u16)v;
            c->pnt = (u16)(v >> 16);
            break;
        }
        case 0xC:
            c->len = merge32(c->len, val, mask) & 0x3FFFFF;
            break;
        }
        return;
    }
    switch (off) {
    case 0x500:
        s_soundcnt = (u16)(merge32(s_soundcnt, val, mask) & 0xBF7F);
        break;
    case 0x504:
        s_bias = (u16)(merge32(s_bias, val, mask) & 0x3FF);
        break;
    case 0x508: {
        int k;
        for (k = 0; k < 2; k++) {
            u32 m = (mask >> (8 * k)) & 0xFF;
            SndCapture *cp = &s_cap[k];
            BOOL was;
            if (!m)
                continue;
            was = (cp->cnt & 0x80) != 0;
            cp->cnt = (u8)(merge32(cp->cnt, val >> (8 * k), m) & 0x8F);
            if (cp->cnt & 0x80) {
                if (!was || !cp->active)
                    cap_start(cp);
            } else {
                cp->active = FALSE;
            }
        }
        break;
    }
    case 0x510: s_cap[0].dad = merge32(s_cap[0].dad, val, mask) & 0x07FFFFFCu; break;
    case 0x514: s_cap[0].len = (u16)merge32(s_cap[0].len, val, mask); break;
    case 0x518: s_cap[1].dad = merge32(s_cap[1].dad, val, mask) & 0x07FFFFFCu; break;
    case 0x51C: s_cap[1].len = (u16)merge32(s_cap[1].len, val, mask); break;
    default: break;
    }
}

int sound_pull(s16 *out, int frames, int rate)
{
    u64 step;
    int i;
    if (rate <= 0) {
        step = (u64)1 << 32; /* no resampling (tests) */
    } else {
        int level = s_ringCount;
#ifdef SND_LAT_SMOOTH
        /* The level the rate follows, averaged over about SND_LAT_SMOOTH samples
         * (port/dc/Makefile). The host there takes 1024 samples at a time; following the
         * level itself would make the pitch flutter with each take. */
        {
            static s64 avg = -1; /* 16.16 */
            s64 f = frames < SND_LAT_SMOOTH ? frames : SND_LAT_SMOOTH;
            if (avg < 0) avg = (s64)s_ringCount << 16;
            avg += (((s64)s_ringCount << 16) - avg) * f / SND_LAT_SMOOTH;
            level = (int)(avg >> 16);
        }
#endif
        step = ((u64)HW_CLOCK_HZ << 32) / ((u64)SND_MIX_CYCLES * (u64)rate);
        if (level > SND_LAT_TARGET) {
            u64 over = (u64)(level - SND_LAT_TARGET);
            if (over > SND_LAT_SPAN)
                over = SND_LAT_SPAN;
            step += step / 200 * over / SND_LAT_SPAN;
        } else {
            step -= step / 200 * (u64)(SND_LAT_TARGET - level) / SND_LAT_TARGET;
        }
    }
    {
        /* Locals for the loop, because the compiler would otherwise reload the file-scope
         * values after every sample stored. */
        u64 frac = s_pullFrac;
        u32 head = (u32)s_ringHead;
        int count = s_ringCount;
        s32 p0 = s_pullPrev[0], p1 = s_pullPrev[1];
        for (i = 0; i < frames; i++) {
            const s16 *next;
            s64 f;
            while (frac >= ((u64)1 << 32) && count > 0) {
                p0 = s_ring[head * 2];
                p1 = s_ring[head * 2 + 1];
                head = (head + 1) % SND_RING;
                count--;
                frac -= (u64)1 << 32;
            }
            if (frac >= ((u64)1 << 32) || count == 0) {
                /* Underflow: pad with silence and wait for more data. */
                s_underflows++;
                out[i * 2] = 0;
                out[i * 2 + 1] = 0;
                continue;
            }
            next = &s_ring[head * 2];
            f = (s64)(frac >> 16);
            out[i * 2] = (s16)(p0 + (((next[0] - p0) * f) >> 16));
            out[i * 2 + 1] = (s16)(p1 + (((next[1] - p1) * f) >> 16));
            frac += step;
        }
        s_pullFrac = frac;
        s_ringHead = (int)head;
        s_ringCount = count;
        s_pullPrev[0] = p0;
        s_pullPrev[1] = p1;
    }
    return frames;
}

void sound_stats(int *buffered, u32 *underflows)
{
    *buffered = s_ringCount;
    *underflows = s_underflows;
}

/* Channels, capture, mixer timing and the resampler's position. The samples in the output
 * ring have not been played yet and are not saved: a load starts with an empty ring. */
void sound_state(HwState *s)
{
    hw_state_section(s, "sound");
    HW_STATE_VAL(s, s_ch);
    s_liveDirty = TRUE;
    HW_STATE_VAL(s, s_cap);
    HW_STATE_VAL(s, s_soundcnt);
    HW_STATE_VAL(s, s_bias);
    HW_STATE_VAL(s, s_nextMix);
    HW_STATE_VAL(s, s_pullFrac);
    HW_STATE_VAL(s, s_pullPrev);
    if (s->loading) {
        memset(s_ring, 0, sizeof(s_ring));
        s_ringHead = 0;
        s_ringCount = 0;
    }
}
