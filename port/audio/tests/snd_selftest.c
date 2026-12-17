/* Self-test for the DS sound engine with a made-up bank, since the game's archive only uses
 * IMA-ADPCM. Each case plays A4 and counts zero crossings; every one should come out at 440 Hz. */
#include "rh_audio/bytes.h"
#include "rh_audio/snd.h"

#include <math.h>
#include <stdio.h>
#include <string.h>

#define RATE 32728
#define WAVE_LEN 32

static uint8_t g_sbnk[0x100];
static uint8_t g_swar[0x200];

static void put_inst(uint8_t *p, uint16_t w0, uint16_t w1, uint8_t root)
{
    rh_wr16le(p, w0);
    rh_wr16le(p + 2, w1);
    p[4] = root;
    p[5] = 127; /* attack */
    p[6] = 127; /* decay */
    p[7] = 127; /* sustain */
    p[8] = 127; /* release */
    p[9] = 64;  /* pan */
}

static void build(void)
{
    uint32_t off, i;
    /* timer for a 32-sample sine at 440 Hz: clock / (440 * 32) */
    uint16_t timer = (uint16_t)(RH_SND_ARM7_CLOCK / 2 / (440 * WAVE_LEN));

    memset(g_sbnk, 0, sizeof(g_sbnk));
    memcpy(g_sbnk, "SBNK", 4);
    memcpy(g_sbnk + 0x10, "DATA", 4);
    rh_wr32le(g_sbnk + 0x38, 4);
    off = 0x3C + 4 * 4;
    /* 0: PCM16 wave 0, 1: PCM8 wave 1, 2: PSG duty 3 (50%), 3: noise */
    rh_wr32le(g_sbnk + 0x3C, 1u | (off << 8));
    put_inst(g_sbnk + off, 0, 0, 69);
    rh_wr32le(g_sbnk + 0x40, 1u | ((off + 10) << 8));
    put_inst(g_sbnk + off + 10, 1, 0, 69);
    rh_wr32le(g_sbnk + 0x44, 2u | ((off + 20) << 8));
    put_inst(g_sbnk + off + 20, 3, 0, 60);
    rh_wr32le(g_sbnk + 0x48, 3u | ((off + 30) << 8));
    put_inst(g_sbnk + off + 30, 0, 0, 60);

    memset(g_swar, 0, sizeof(g_swar));
    memcpy(g_swar, "SWAR", 4);
    memcpy(g_swar + 0x10, "DATA", 4);
    rh_wr32le(g_swar + 0x38, 2);
    off = 0x44;
    /* PCM16 sine, looped from the start. */
    rh_wr32le(g_swar + 0x3C, off);
    g_swar[off] = 1;
    g_swar[off + 1] = 1;
    rh_wr16le(g_swar + off + 2, 32000);
    rh_wr16le(g_swar + off + 4, timer);
    rh_wr16le(g_swar + off + 6, 0);
    rh_wr32le(g_swar + off + 8, WAVE_LEN * 2 / 4);
    for (i = 0; i < WAVE_LEN; i++)
        rh_wr16le(g_swar + off + 12 + 2 * i,
                  (uint16_t)(int16_t)(20000.0 * sin(2 * 3.14159265358979 * i / WAVE_LEN)));
    off += 12 + WAVE_LEN * 2;
    /* PCM8 sine. */
    rh_wr32le(g_swar + 0x40, off);
    g_swar[off] = 0;
    g_swar[off + 1] = 1;
    rh_wr16le(g_swar + off + 2, 32000);
    rh_wr16le(g_swar + off + 4, timer);
    rh_wr16le(g_swar + off + 6, 0);
    rh_wr32le(g_swar + off + 8, WAVE_LEN / 4);
    for (i = 0; i < WAVE_LEN; i++)
        g_swar[off + 12 + i] = (uint8_t)(int8_t)(100.0 * sin(2 * 3.14159265358979 * i / WAVE_LEN));
}

static int run(int program, const char *name, int expect_tone)
{
    static rh_snd snd;
    static int16_t pcm[RATE * 2];
    rh_snd_bank bank;
    /* prog N; tempo 120; note 69 vel 127 len 48; end */
    uint8_t seq[] = { 0x81, 0, 0xE1, 120, 0, 69, 127, 48, 0xFF };
    int crossings = 0, peak = 0, i, prev = 0;
    double hz;

    seq[1] = (uint8_t)program;
    memset(&bank, 0, sizeof(bank));
    bank.sbnk.data = g_sbnk;
    bank.sbnk.size = sizeof(g_sbnk);
    bank.swar[0].data = g_swar;
    bank.swar[0].size = sizeof(g_swar);

    rh_snd_init(&snd, RATE);
    snd.interpolate = 0;
    if (rh_snd_start_seq(&snd, 0, seq, sizeof(seq), 0, &bank) != 0) {
        printf("%-6s start failed\n", name);
        return 1;
    }
    rh_snd_render(&snd, pcm, RATE);

    /* Measure over 0.1..0.4 s, well inside the 0.5 s note. */
    for (i = RATE / 10; i < RATE * 4 / 10; i++) {
        int v = pcm[2 * i];
        if (v < 0 ? -v > peak : v > peak)
            peak = v < 0 ? -v : v;
        if (i > RATE / 10 && ((prev < 0 && v >= 0)))
            crossings++;
        prev = v;
    }
    hz = crossings / 0.3;
    printf("%-6s peak %5d, %6.1f Hz\n", name, peak, hz);
    if (peak < 1000)
        return 1;
    if (expect_tone && fabs(hz - 440.0) > 440.0 * 0.01)
        return 1;
    /* Noise at key 69 steps the LFSR at 3520 Hz; a random +/- sequence
     * crosses zero upwards on about a quarter of the steps. */
    if (!expect_tone && (hz < 600.0 || hz > 1200.0))
        return 1;
    /* After the note and its release, the channel must be silent. */
    for (i = RATE * 8 / 10; i < RATE; i++) {
        if (pcm[2 * i] != 0) {
            printf("%-6s still sounding after release\n", name);
            return 1;
        }
    }
    return 0;
}

int main(void)
{
    int fails = 0;
    build();
    fails += run(0, "PCM16", 1);
    fails += run(1, "PCM8", 1);
    fails += run(2, "PSG", 1);
    fails += run(3, "noise", 0);
    printf(fails ? "FAIL\n" : "OK\n");
    return fails ? 1 : 0;
}
