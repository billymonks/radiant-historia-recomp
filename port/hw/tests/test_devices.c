/* Tests for sound.c, spi.c, rtc.c and backup.c. The functions from hw.h are stubs here.
 * Usage: test_devices [temp dir for save files] */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "hw.h"
#include "state.h"

/* ---- Core stubs ---- */

u8 hw_main_ram[HW_MAIN_RAM_SIZE];
HwInput hw_input;
static u64 g_now;
static int g_irq[2][32];

void hw_irq_raise(int cpu, int bit)
{
    if (bit >= 0 && bit < 32)
        g_irq[cpu & 1][bit]++;
}

u64 hw_now(void)
{
    return g_now;
}

static u32 ram_ofs(u32 addr)
{
    return addr & (HW_MAIN_RAM_SIZE - 1);
}

u32 hw_read32(int cpu, u32 addr)
{
    u32 a = ram_ofs(addr & ~3u);
    (void)cpu;
    return (u32)hw_main_ram[a] | ((u32)hw_main_ram[a + 1] << 8) | ((u32)hw_main_ram[a + 2] << 16) |
           ((u32)hw_main_ram[a + 3] << 24);
}

u16 hw_read16(int cpu, u32 addr)
{
    u32 a = ram_ofs(addr & ~1u);
    (void)cpu;
    return (u16)(hw_main_ram[a] | (hw_main_ram[a + 1] << 8));
}

void hw_write16(int cpu, u32 addr, u16 val)
{
    u32 a = ram_ofs(addr & ~1u);
    (void)cpu;
    hw_main_ram[a] = (u8)val;
    hw_main_ram[a + 1] = (u8)(val >> 8);
}

/* ---- Test helpers ---- */

static int g_fail, g_checks;

#define CHECK(cond, ...)                                    \
    do {                                                    \
        g_checks++;                                         \
        if (!(cond)) {                                      \
            g_fail++;                                       \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);     \
            printf(__VA_ARGS__);                            \
            printf("\n");                                   \
        }                                                   \
    } while (0)

static void ram_w8(u32 addr, u8 v) { hw_main_ram[ram_ofs(addr)] = v; }
static void ram_w16(u32 addr, u16 v) { hw_write16(HW_ARM7, addr, v); }
static void ram_w32(u32 addr, u32 v)
{
    ram_w16(addr, (u16)v);
    ram_w16(addr + 2, (u16)(v >> 16));
}

/* I/O writes of 8/16/32 bits converted to the aligned word + mask convention. */
static void io_w(void (*fn)(u32, u32, u32), u32 addr, u32 val, int size)
{
    u32 sh = (addr & 3) * 8;
    u32 m = size == 1 ? 0xFFu : size == 2 ? 0xFFFFu : 0xFFFFFFFFu;
    fn(addr & ~3u, val << sh, m << sh);
}

static u32 io_r(u32 (*fn)(u32), u32 addr, int size)
{
    u32 v = fn(addr & ~3u) >> ((addr & 3) * 8);
    return size == 1 ? (v & 0xFF) : size == 2 ? (v & 0xFFFF) : v;
}

static s32 floor_div(s64 a, s64 b)
{
    s64 q = a / b;
    if ((a % b != 0) && ((a < 0) != (b < 0)))
        q--;
    return (s32)q;
}

/* Expected host sample for one channel: volume 127, divider 1, full left pan, master 127,
 * bias 0x200. Matches the hardware stages: 16.8 after pan, master N/128/64, 6 extra bits. */
static s32 expect_left(s32 sample)
{
    s64 l = floor_div((s64)sample * 16 * 127 * 128, 1024);
    return floor_div(l * 127, 32768);
}

/* ---- Sound ---- */

#define SND_CH(n, reg) (0x04000400u + (n) * 0x10u + (reg))

static void snd_w(u32 addr, u32 val, int size) { io_w(sound_write32, addr, val, size); }

static void snd_start(int ch, u32 sad, u16 tmr, u16 pnt, u32 len, u32 cnt)
{
    snd_w(SND_CH(ch, 4), sad, 4);
    snd_w(SND_CH(ch, 8), tmr, 2);
    snd_w(SND_CH(ch, 0xA), pnt, 2);
    snd_w(SND_CH(ch, 0xC), len, 4);
    snd_w(SND_CH(ch, 0), cnt | 0x80000000u, 4);
}

static void snd_setup(void)
{
    g_now = 0;
    sound_reset();
    snd_w(0x04000500, 0x8000 | 127, 2);
}

static void run_mixes(int n)
{
    g_now += (u64)n * 1024;
    sound_run();
}

#define CNT_PCM8 (0u << 29)
#define CNT_PCM16 (1u << 29)
#define CNT_ADPCM (2u << 29)
#define CNT_PSG (3u << 29)
#define CNT_LOOP (1u << 27)
#define CNT_ONESHOT (2u << 27)

static void test_pcm16(void)
{
    enum { N = 64 };
    s16 out[2 * 80];
    s32 smp[N];
    int i;
    snd_setup();
    for (i = 0; i < N; i++) {
        smp[i] = (s32)((i * 7919) % 60001) - 30000;
        ram_w16(0x02001000 + i * 2, (u16)smp[i]);
    }
    /* TMR 0xFE00: 512 ticks per sample = exactly one sample per mixer output. */
    snd_start(0, 0x02001000, 0xFE00, 0, N / 2, 127 | CNT_PCM16 | CNT_ONESHOT);
    run_mixes(N + 6);
    CHECK(sound_pull(out, N + 5, 0) == N + 5, "pull count");
    for (i = 0; i < N; i++) {
        double ideal = smp[i] * (127.0 / 128) * (127.0 / 128);
        CHECK(out[i * 2] == expect_left(smp[i]), "pcm16 L[%d] = %d, want %d", i, out[i * 2],
              expect_left(smp[i]));
        CHECK(out[i * 2] - ideal < 1.5 && ideal - out[i * 2] < 1.5, "pcm16 gain at %d", i);
        CHECK(out[i * 2 + 1] == 0, "pcm16 R[%d] = %d (pan left)", i, out[i * 2 + 1]);
    }
    for (i = N; i < N + 5; i++)
        CHECK(out[i * 2] == 0, "one-shot silent after end: L[%d] = %d", i, out[i * 2]);
    CHECK(!(io_r(sound_read32, SND_CH(0, 0), 4) & 0x80000000u), "one-shot clears busy");
}

static void test_pcm8_volume(void)
{
    s16 out[2 * 16];
    int i;
    snd_setup();
    for (i = 0; i < 8; i++)
        ram_w8(0x02001800 + i, (u8)(s8)(i * 30 - 100));
    /* Volume 64, divider /4 (shift 2), pan 64 (center), loop from word 1. */
    snd_start(1, 0x02001800, 0xFE00, 1, 1, 64 | (2u << 8) | (64u << 16) | CNT_PCM8 | CNT_LOOP);
    run_mixes(13);
    sound_pull(out, 12, 0);
    for (i = 0; i < 12; i++) {
        int idx = i < 8 ? i : 4 + (i - 8) % 4;
        s32 s = (s32)(s8)(idx * 30 - 100) * 256;
        s64 v = (s64)((s * 16) >> 2) * 64;
        s64 l = (v * 64) >> 10;
        s32 want = floor_div(l * 127, 32768);
        CHECK(out[i * 2] == want && out[i * 2 + 1] == want, "pcm8 [%d] = %d/%d, want %d", i,
              out[i * 2], out[i * 2 + 1], want);
    }
    CHECK(io_r(sound_read32, SND_CH(1, 0), 4) & 0x80000000u, "looping channel stays busy");
}

static const int k_idx[8] = { -1, -1, -1, -1, 2, 4, 6, 8 };
static const int k_step[89] = {
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23, 25, 28, 31, 34, 37, 41, 45, 50, 55, 60,
    66, 73, 80, 88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279, 307, 337, 371,
    408, 449, 494, 544, 598, 658, 724, 796, 876, 963, 1060, 1166, 1282, 1411, 1552, 1707,
    1878, 2066, 2272, 2499, 2749, 3024, 3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132,
    7845, 8630, 9493, 10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623,
    27086, 29794, 32767
};

/* Reference decoder following GBATEK's description. */
static void ref_adpcm(int *pcm, int *index, int nib)
{
    int t = k_step[*index];
    int diff = t / 8;
    if (nib & 1) diff += t / 4;
    if (nib & 2) diff += t / 2;
    if (nib & 4) diff += t;
    if (nib & 8) {
        *pcm -= diff;
        if (*pcm < -0x7FFF) *pcm = -0x7FFF;
    } else {
        *pcm += diff;
        if (*pcm > 0x7FFF) *pcm = 0x7FFF;
    }
    *index += k_idx[nib & 7];
    if (*index < 0) *index = 0;
    if (*index > 88) *index = 88;
}

static void test_adpcm(void)
{
    enum { DATA_WORDS = 3, TOTAL = DATA_WORDS * 8, LOOP = 8, RUN = TOTAL + 2 * (TOTAL - LOOP) + 3 };
    u8 nibs[TOTAL];
    int expect[RUN];
    s16 out[2 * RUN];
    int i, pcm = 1000, index = 20, loopPcm = 0, loopIndex = 0;
    u32 base = 0x02002000;

    snd_setup();
    srand(1234);
    for (i = 0; i < TOTAL; i++)
        nibs[i] = (u8)(rand() & 0xF);
    ram_w32(base, 1000u | (20u << 16));
    for (i = 0; i < TOTAL; i += 2)
        ram_w8(base + 4 + i / 2, (u8)(nibs[i] | (nibs[i + 1] << 4)));

    for (i = 0; i < TOTAL; i++) {
        if (i == LOOP) {
            loopPcm = pcm;
            loopIndex = index;
        }
        ref_adpcm(&pcm, &index, nibs[i]);
        expect[i] = pcm;
    }
    for (; i < RUN; i++) {
        int p = LOOP + (i - TOTAL) % (TOTAL - LOOP);
        if (p == LOOP) {
            pcm = loopPcm;
            index = loopIndex;
        }
        ref_adpcm(&pcm, &index, nibs[p]);
        expect[i] = pcm;
    }

    /* PNT = 2 words (header + 1 data word): loop starts at sample 8. LEN = 2 more words. */
    snd_start(2, base, 0xFE00, 2, 2, 127 | CNT_ADPCM | CNT_LOOP);
    run_mixes(RUN + 1);
    sound_pull(out, RUN, 0);
    for (i = 0; i < RUN; i++)
        CHECK(out[i * 2] == expect_left(expect[i]), "adpcm [%d] = %d, want %d (pcm %d)", i,
              out[i * 2], expect_left(expect[i]), expect[i]);
}

static void test_psg(void)
{
    int duty, i;
    for (duty = 0; duty < 8; duty++) {
        s16 out[2 * 24];
        int highs = 0;
        snd_setup();
        snd_start(8, 0, 0xFE00, 0, 0, 127 | ((u32)duty << 24) | CNT_PSG);
        run_mixes(25);
        sound_pull(out, 24, 0);
        for (i = 0; i < 8; i++) {
            CHECK(out[i * 2] == expect_left(0x7FFF) || out[i * 2] == expect_left(-0x7FFF),
                  "psg level %d", out[i * 2]);
            if (out[i * 2] > 0)
                highs++;
        }
        CHECK(highs == duty + 1, "duty %d: %d of 8 high", duty, highs);
        for (i = 8; i < 24; i++)
            CHECK(out[i * 2] == out[(i - 8) * 2], "psg period 8 (duty %d, %d)", duty, i);
    }
    /* PSG format on channels 0-7 is silent. */
    {
        s16 out[2 * 8];
        snd_setup();
        snd_start(3, 0, 0xFE00, 0, 0, 127 | (3u << 24) | CNT_PSG);
        run_mixes(9);
        sound_pull(out, 8, 0);
        for (i = 0; i < 8; i++)
            CHECK(out[i * 2] == 0, "psg on channel 3 silent");
    }
    /* Noise on channel 14: both levels appear, not periodic over 8. */
    {
        s16 out[2 * 64];
        int lo = 0, hi = 0;
        snd_setup();
        snd_start(14, 0, 0xFE00, 0, 0, 127 | CNT_PSG);
        run_mixes(65);
        sound_pull(out, 64, 0);
        for (i = 0; i < 64; i++) {
            if (out[i * 2] == expect_left(0x7FFF)) hi++;
            else if (out[i * 2] == expect_left(-0x7FFF)) lo++;
        }
        CHECK(hi + lo == 64 && hi > 8 && lo > 8, "noise levels hi %d lo %d", hi, lo);
    }
}

static void test_resample(void)
{
    s16 out[2 * 1200];
    int i, bad = 0;
    snd_setup();
    for (i = 0; i < 8; i++)
        ram_w16(0x02001C00 + i * 2, 12000);
    snd_start(0, 0x02001C00, 0xFC00, 0, 4, 127 | CNT_PCM16 | CNT_LOOP);
    run_mixes(512); /* 512 frames at 32768 Hz = 750 frames at 48000 Hz */
    sound_pull(out, 1000, 48000);
    for (i = 0; i < 745; i++)
        if (out[i * 2] != expect_left(12000))
            bad++;
    CHECK(bad == 0, "resampled constant: %d frames differ", bad);
    for (i = 760; i < 1000; i++) /* 512 frames last ~751 frames at 48 kHz, a few more while the ring
                                     is below its target and drains slowly */
        if (out[i * 2] != 0)
            bad++;
    CHECK(bad == 0, "underflow pads with silence");
    /* Ring keeps flowing after an underflow. */
    run_mixes(64);
    sound_pull(out, 32, 48000);
    CHECK(out[2 * 16] == expect_left(12000), "data after underflow");

    /* Overflow drops the oldest frames; a full ring drains faster than real time. */
    run_mixes(40000);
    for (i = 0, bad = 0; i < 20; i++) {
        int k;
        sound_pull(out, 1000, 48000);
        for (k = 0; k < 1000; k++)
            if (out[k * 2] != expect_left(12000))
                bad++;
        run_mixes(683); /* 1000 frames at 48 kHz */
    }
    CHECK(bad == 0, "full ring: %d frames differ", bad);
}

static void test_capture(void)
{
    int i;
    u32 dst = 0x02003000;
    snd_setup();
    for (i = 0; i < 16; i++)
        ram_w16(dst + i * 2, 0xAAAA);
    for (i = 0; i < 8; i++)
        ram_w16(0x02001E00 + i * 2, 0x1000);
    snd_w(SND_CH(1, 8), 0xFE00, 2); /* capture 0 runs on channel 1's timer */
    snd_w(0x04000510, dst, 4);
    snd_w(0x04000514, 4, 2); /* 4 words = 8 PCM16 samples */
    snd_start(0, 0x02001E00, 0xFE00, 0, 4, 127 | CNT_PCM16 | CNT_LOOP);
    snd_w(0x04000508, 0x80 | 0x04, 1); /* start, one-shot, PCM16, source left mixer */
    run_mixes(12);
    for (i = 0; i < 8; i++) {
        s32 want = (0x1000 * 254) >> 8;
        CHECK((s16)hw_read16(HW_ARM7, dst + i * 2) == want, "capture [%d] = %d, want %d", i,
              (s16)hw_read16(HW_ARM7, dst + i * 2), want);
    }
    CHECK(hw_read16(HW_ARM7, dst + 16) == 0xAAAA, "capture stops at LEN");
    CHECK(!(io_r(sound_read32, 0x04000508, 1) & 0x80), "one-shot capture clears busy");
}

/* ---- SPI ---- */

static void spi_cnt(u16 v) { io_w(spi_write32, 0x040001C0, v, 2); }
static u8 spi_xfer(u8 v)
{
    io_w(spi_write32, 0x040001C2, v, 1);
    return (u8)io_r(spi_read32, 0x040001C2, 1);
}

#define SPI_EN 0x8000
#define SPI_HOLD 0x0800
#define SPI_FW 0x0100
#define SPI_TSC 0x0200

/* GBATEK's CRC16 formulation, kept literal as an independent check. */
static u16 crc16_gbatek(u32 crc, const u8 *p, int n)
{
    static const u32 val[8] = { 0xC0C1, 0xC181, 0xC301, 0xC601, 0xCC01, 0xD801, 0xF001, 0xA001 };
    int i, j;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (j = 0; j < 8; j++) {
            u32 carry = crc & 1;
            crc >>= 1;
            if (carry)
                crc ^= val[j] << (7 - j);
        }
    }
    return (u16)crc;
}

static void fw_read(u32 addr, u8 *out, int n)
{
    int i;
    spi_cnt(SPI_EN | SPI_FW | SPI_HOLD);
    spi_xfer(0x03);
    spi_xfer((u8)(addr >> 16));
    spi_xfer((u8)(addr >> 8));
    spi_xfer((u8)addr);
    for (i = 0; i < n; i++) {
        if (i == n - 1)
            spi_cnt(SPI_EN | SPI_FW);
        out[i] = spi_xfer(0);
    }
}

static void test_firmware(void)
{
    u8 us[0x70], blk[0x100], hdr[0x40], id[3];
    static const char nick[] = "Player";
    int i, c;
    spi_reset();
    CHECK(crc16_gbatek(0xFFFF, (const u8 *)"123456789", 9) == 0x4B37, "CRC16 reference vector");

    spi_firmware_user_settings(us);
    CHECK(us[0] == 5 && us[1] == 0, "user settings version");
    CHECK(us[3] == 1 && us[4] == 1, "birthday 1/1");
    for (i = 0; i < 6; i++)
        CHECK(us[6 + i * 2] == (u8)nick[i] && us[7 + i * 2] == 0, "nickname char %d", i);
    CHECK(us[0x1A] == 6, "nickname length");
    CHECK((us[0x64] & 7) == 1, "language English");
    CHECK((us[0x65] & 0xEC) == 0xEC && !(us[0x65] & 0x02), "settings-present flags");

    /* Both copies through SPI READ, CRC per GBATEK. */
    for (c = 0; c < 2; c++) {
        fw_read(0x3FE00 + c * 0x100, blk, 0x100);
        CHECK(memcmp(blk, us, 0x70) == 0, "copy %d matches spi_firmware_user_settings", c);
        CHECK((blk[0x72] | (blk[0x73] << 8)) == crc16_gbatek(0xFFFF, blk, 0x70),
              "copy %d CRC16", c);
        CHECK((blk[0x70] | (blk[0x71] << 8)) == c + 1, "copy %d update counter", c);
    }
    fw_read(0, hdr, sizeof(hdr));
    CHECK(hdr[0x1D] == 0xFF, "console type DS");
    CHECK((hdr[0x20] | (hdr[0x21] << 8)) * 8 == 0x3FE00, "user settings offset");

    /* FAST READ with a dummy byte. */
    spi_cnt(SPI_EN | SPI_FW | SPI_HOLD);
    spi_xfer(0x0B);
    spi_xfer(0x03);
    spi_xfer(0xFE);
    spi_xfer(0x06);
    spi_xfer(0);
    blk[0] = spi_xfer(0);
    spi_cnt(SPI_EN | SPI_FW);
    blk[1] = spi_xfer(0);
    CHECK(blk[0] == 'P' && blk[1] == 0, "fast read");

    spi_cnt(SPI_EN | SPI_FW | SPI_HOLD);
    spi_xfer(0x9F);
    id[0] = spi_xfer(0);
    id[1] = spi_xfer(0);
    spi_cnt(SPI_EN | SPI_FW);
    id[2] = spi_xfer(0);
    CHECK(id[0] == 0x20 && id[1] == 0x40 && id[2] == 0x12, "RDID");

    /* Power management: battery OK, IRQ after transfers when enabled. */
    memset(g_irq, 0, sizeof(g_irq));
    spi_cnt(SPI_EN | SPI_HOLD | 0x4000 | 2);
    spi_xfer(0x81);
    spi_cnt(SPI_EN | 0x4000 | 2);
    CHECK((spi_xfer(0) & 1) == 0, "battery OK");
    CHECK(g_irq[HW_ARM7][IRQ_SPI] == 2, "SPI IRQ per transfer (%d)", g_irq[HW_ARM7][IRQ_SPI]);
    spi_cnt(SPI_EN | SPI_HOLD | 2);
    spi_xfer(0x00); /* write reg 0 */
    spi_cnt(SPI_EN | 2);
    spi_xfer(0x05);
    spi_cnt(SPI_EN | SPI_HOLD | 2);
    spi_xfer(0x80);
    spi_cnt(SPI_EN | 2);
    CHECK(spi_xfer(0) == 0x05, "power register 0 write/read");
    spi_cnt(SPI_EN | SPI_HOLD | 2);
    spi_xfer(0x80 | 0x40);
    spi_cnt(SPI_EN | 2);
    CHECK(spi_xfer(0) == 0, "unknown power register reads 0");
}

static int tsc_read(u8 ctrl)
{
    int hi, lo;
    spi_cnt(SPI_EN | SPI_TSC | SPI_HOLD | 1);
    spi_xfer(ctrl);
    hi = spi_xfer(0);
    spi_cnt(SPI_EN | SPI_TSC | 1);
    lo = spi_xfer(0);
    return ((hi << 8) | lo) >> 3;
}

static void test_touch(void)
{
    u8 us[0x70];
    int ax1, ay1, sx1, sy1, ax2, ay2, sx2, sy2, px, py, bad = 0;
    spi_reset();
    spi_firmware_user_settings(us);
    ax1 = us[0x58] | (us[0x59] << 8);
    ay1 = us[0x5A] | (us[0x5B] << 8);
    sx1 = us[0x5C];
    sy1 = us[0x5D];
    ax2 = us[0x5E] | (us[0x5F] << 8);
    ay2 = us[0x60] | (us[0x61] << 8);
    sx2 = us[0x62];
    sy2 = us[0x63];

    hw_input.penDown = TRUE;
    for (py = 0; py < 192; py += 7) {
        for (px = 0; px < 256; px += 5) {
            int ax, ay, x, y;
            hw_input.penX = px;
            hw_input.penY = py;
            ax = tsc_read(0xD0); /* X, 12-bit */
            ay = tsc_read(0x90); /* Y, 12-bit */
            x = sx1 + floor_div((s64)(ax - ax1) * (sx2 - sx1) + (ax2 - ax1) / 2, ax2 - ax1);
            y = sy1 + floor_div((s64)(ay - ay1) * (sy2 - sy1) + (ay2 - ay1) / 2, ay2 - ay1);
            if (x != px || y != py) {
                if (bad < 5)
                    printf("  touch (%d,%d) -> adc (%d,%d) -> (%d,%d)\n", px, py, ax, ay, x, y);
                bad++;
            }
        }
    }
    CHECK(bad == 0, "touch round trip: %d mismatches", bad);

    /* Overlapped conversions: next control byte sent while reading the low byte. */
    {
        int hi, lo, x1, y1;
        hw_input.penX = 100;
        hw_input.penY = 50;
        spi_cnt(SPI_EN | SPI_TSC | SPI_HOLD | 1);
        spi_xfer(0xD0);
        hi = spi_xfer(0);
        lo = spi_xfer(0x90);
        x1 = ((hi << 8) | lo) >> 3;
        hi = spi_xfer(0);
        spi_cnt(SPI_EN | SPI_TSC | 1);
        lo = spi_xfer(0);
        y1 = ((hi << 8) | lo) >> 3;
        CHECK(x1 == tsc_read(0xD0) && y1 == tsc_read(0x90), "overlapped TSC reads");
        /* 8-bit mode */
        spi_cnt(SPI_EN | SPI_TSC | SPI_HOLD | 1);
        spi_xfer(0xD8);
        hi = spi_xfer(0);
        spi_cnt(SPI_EN | SPI_TSC | 1);
        lo = spi_xfer(0);
        CHECK((((hi << 8) | lo) >> 7) == (x1 >> 4), "8-bit mode");
    }

    hw_input.penDown = FALSE;
    CHECK(tsc_read(0xD0) == 0, "no touch: X = 0");
    CHECK(tsc_read(0x90) == 0xFFF, "no touch: Y = 0xFFF");
    CHECK(tsc_read(0xB0) == 0, "no touch: Z1 = 0");
}

/* ---- RTC ---- */

static void rtc_w(u16 v) { io_w(rtc_write32, 0x04000138, v, 2); }

/* libnds-style transaction: command MSB first, parameters and results LSB first. */
static void rtc_xfer(u8 cmd, const u8 *param, int np, u8 *res, int nr)
{
    int i, b;
    rtc_w(0x70 | 0x02);        /* CS low, SCK high, all lines driven */
    rtc_w(0x70 | 0x04 | 0x02); /* CS high */
    for (b = 7; b >= 0; b--) {
        int bit = (cmd >> b) & 1;
        rtc_w((u16)(0x74 | bit));
        rtc_w((u16)(0x76 | bit));
    }
    for (i = 0; i < np; i++) {
        for (b = 0; b < 8; b++) {
            int bit = (param[i] >> b) & 1;
            rtc_w((u16)(0x74 | bit));
            rtc_w((u16)(0x76 | bit));
        }
    }
    for (i = 0; i < nr; i++) {
        u8 v = 0;
        for (b = 0; b < 8; b++) {
            rtc_w(0x64);       /* SIO input, SCK low */
            rtc_w(0x66);       /* SCK high */
            v |= (u8)((io_r(rtc_read32, 0x04000138, 2) & 1) << b);
        }
        res[i] = v;
    }
    rtc_w(0x70 | 0x02); /* CS low */
}

static BOOL bcd_ok(u8 v)
{
    return (v & 0xF) <= 9 && (v >> 4) <= 9;
}

static int bcd(u8 v)
{
    return (v >> 4) * 10 + (v & 0xF);
}

static time_t rtc_to_time(const u8 *d)
{
    struct tm t;
    memset(&t, 0, sizeof(t));
    t.tm_year = 100 + bcd(d[0]);
    t.tm_mon = bcd(d[1]) - 1;
    t.tm_mday = bcd(d[2]);
    t.tm_hour = bcd(d[4] & 0x3F);
    t.tm_min = bcd(d[5]);
    t.tm_sec = bcd(d[6]);
    t.tm_isdst = -1;
    return mktime(&t);
}

static void test_rtc(void)
{
    u8 st, d[7];
    time_t t0, t1, tr;
    struct tm lt;
    int i;
    rtc_reset();

    rtc_xfer(0x61, NULL, 0, &st, 1); /* status 1 */
    CHECK(st & 0x02, "24-hour mode");
    CHECK(!(st & 0xC0), "no power-loss flags (0x%02X)", st);

    t0 = time(NULL);
    rtc_xfer(0x65, NULL, 0, d, 7); /* date + time */
    t1 = time(NULL);
    for (i = 0; i < 7; i++)
        CHECK(bcd_ok(i == 4 ? (u8)(d[i] & 0x3F) : d[i]), "BCD byte %d = 0x%02X", i, d[i]);
    tr = rtc_to_time(d);
    CHECK(tr >= t0 - 1 && tr <= t1 + 1, "RTC time matches host (%ld vs %ld)", (long)tr, (long)t0);
    lt = *localtime(&tr);
    CHECK(d[3] == lt.tm_wday, "day of week %d vs %d", d[3], lt.tm_wday);
    CHECK(((d[4] & 0x40) != 0) == (bcd(d[4] & 0x3F) >= 12), "PM flag");

    /* Time only (3 bytes). */
    rtc_xfer(0x67, NULL, 0, d, 3);
    CHECK(bcd_ok(d[0] & 0x3F) && bcd_ok(d[1]) && bcd_ok(d[2]), "time BCD");

    /* Setting the clock: 2010-05-06 (Thursday) 07:08:09. */
    {
        static const u8 set[7] = { 0x10, 0x05, 0x06, 0x04, 0x07, 0x08, 0x09 };
        rtc_xfer(0x64, set, 7, NULL, 0);
        rtc_xfer(0x65, NULL, 0, d, 7);
        CHECK(d[0] == 0x10 && d[1] == 0x05 && d[2] == 0x06 && d[3] == 4, "date after set");
        CHECK((d[4] & 0x3F) == 0x07 && d[5] == 0x08 && (d[6] == 0x09 || d[6] == 0x10),
              "time after set %02X:%02X:%02X", d[4], d[5], d[6]);
    }

    /* 12-hour mode: write status 1 with bit 1 clear. */
    {
        u8 s1 = 0x00, tm3[3];
        static const u8 set[3] = { 0x15, 0x30, 0x00 }; /* 15:30:00 in 24h form */
        u8 s24 = 0x02;
        rtc_xfer(0x60, &s24, 1, NULL, 0);
        rtc_xfer(0x66, set, 3, NULL, 0);
        rtc_xfer(0x60, &s1, 1, NULL, 0);
        rtc_xfer(0x67, NULL, 0, tm3, 3);
        CHECK(tm3[0] == (0x40 | 0x03), "12-hour mode hour byte 0x%02X", tm3[0]);
        rtc_xfer(0x60, &s24, 1, NULL, 0);
    }

    /* Alarm / INT registers accepted and read back. */
    {
        static const u8 al[3] = { 0x01, 0x12, 0x34 };
        u8 back[3];
        rtc_xfer(0x6A, al, 3, NULL, 0); /* INT2 write */
        rtc_xfer(0x6B, NULL, 0, back, 3);
        CHECK(memcmp(al, back, 3) == 0, "INT2 register");
    }
}

/* ---- Backup ---- */

static u8 bk_xfer(u8 v, BOOL hold) { return backup_spi_transfer(v, hold); }

/* Sends `out`, then reads `nin` bytes; chip select released at the end. */
static void bk_cmd(const u8 *out, int nout, u8 *in, int nin)
{
    int i;
    for (i = 0; i < nout; i++)
        bk_xfer(out[i], i < nout - 1 || nin > 0);
    for (i = 0; i < nin; i++)
        in[i] = bk_xfer(0, i < nin - 1);
}

static void bk_simple(u8 cmd)
{
    bk_xfer(cmd, FALSE);
}

static long file_size(const char *path)
{
    FILE *f = fopen(path, "rb");
    long n;
    if (!f)
        return -1;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fclose(f);
    return n;
}

static void test_eeprom(const char *dir)
{
    char path[1024];
    u8 cmd[64], in[256], st;
    int i;
    snprintf(path, sizeof(path), "%s/test_eeprom64k.sav", dir);
    remove(path);
    backup_reset(path, BACKUP_EEPROM_64K);

    cmd[0] = 0x03; cmd[1] = 0x12; cmd[2] = 0x34;
    bk_cmd(cmd, 3, in, 4);
    CHECK(in[0] == 0xFF && in[3] == 0xFF, "blank EEPROM reads 0xFF");

    /* Write without WREN is ignored. */
    cmd[0] = 0x02; cmd[1] = 0x12; cmd[2] = 0x34; cmd[3] = 0x55;
    bk_cmd(cmd, 4, NULL, 0);
    cmd[0] = 0x03;
    bk_cmd(cmd, 3, in, 1);
    CHECK(in[0] == 0xFF, "write needs WREN");

    bk_simple(0x06);
    cmd[0] = 0x05;
    bk_cmd(cmd, 1, &st, 1);
    CHECK(st & 0x02, "WEL set");
    cmd[0] = 0x02; cmd[1] = 0x12; cmd[2] = 0x34;
    for (i = 0; i < 16; i++)
        cmd[3 + i] = (u8)(0xA0 + i);
    bk_cmd(cmd, 19, NULL, 0);
    cmd[0] = 0x05;
    bk_cmd(cmd, 1, &st, 1);
    CHECK(!(st & 0x03), "WEL cleared after write, not busy");
    cmd[0] = 0x03;
    bk_cmd(cmd, 3, in, 16);
    for (i = 0; i < 16; i++)
        CHECK(in[i] == 0xA0 + i, "eeprom readback %d", i);

    /* Page write wraps within the 128-byte page. */
    bk_simple(0x06);
    cmd[0] = 0x02; cmd[1] = 0x20; cmd[2] = 0x7E;
    for (i = 0; i < 4; i++)
        cmd[3 + i] = (u8)(0x10 + i);
    bk_cmd(cmd, 7, NULL, 0);
    cmd[0] = 0x03; cmd[1] = 0x20; cmd[2] = 0x7E;
    bk_cmd(cmd, 3, in, 4);
    CHECK(in[0] == 0x10 && in[1] == 0x11 && in[2] == 0xFF, "page end");
    cmd[2] = 0x00;
    bk_cmd(cmd, 3, in, 2);
    CHECK(in[0] == 0x12 && in[1] == 0x13, "page wrap");

    backup_flush();
    CHECK(file_size(path) == 0x10000, "save file size %ld", file_size(path));
    backup_reset(path, BACKUP_EEPROM_64K);
    cmd[0] = 0x03; cmd[1] = 0x12; cmd[2] = 0x34;
    bk_cmd(cmd, 3, in, 16);
    for (i = 0; i < 16; i++)
        CHECK(in[i] == 0xA0 + i, "eeprom persisted %d", i);

    /* EEPROM 8K: 2 address bytes, 32-byte pages. */
    snprintf(path, sizeof(path), "%s/test_eeprom8k.sav", dir);
    remove(path);
    backup_reset(path, BACKUP_EEPROM_8K);
    bk_simple(0x06);
    cmd[0] = 0x02; cmd[1] = 0x1F; cmd[2] = 0xF0; cmd[3] = 0x77;
    bk_cmd(cmd, 4, NULL, 0);
    cmd[0] = 0x03;
    bk_cmd(cmd, 3, in, 1);
    CHECK(in[0] == 0x77, "eeprom 8K readback");
    backup_flush();
    CHECK(file_size(path) == 0x2000, "eeprom 8K file size");
    remove(path);
}

static void test_flash(const char *dir)
{
    char path[1024];
    u8 cmd[300], in[300];
    int i;
    snprintf(path, sizeof(path), "%s/test_flash512k.sav", dir);
    remove(path);
    backup_reset(path, BACKUP_FLASH_512K);

    cmd[0] = 0x9F;
    bk_cmd(cmd, 1, in, 3);
    CHECK(in[0] == 0x20 && in[2] == 0x13, "flash RDID %02X %02X %02X", in[0], in[1], in[2]);

    /* PAGE WRITE then READ / FAST READ. */
    bk_simple(0x06);
    cmd[0] = 0x0A; cmd[1] = 0x01; cmd[2] = 0x23; cmd[3] = 0x00;
    for (i = 0; i < 256; i++)
        cmd[4 + i] = (u8)(i ^ 0x5A);
    bk_cmd(cmd, 260, NULL, 0);
    cmd[0] = 0x03;
    bk_cmd(cmd, 4, in, 256);
    for (i = 0; i < 256; i++)
        if (in[i] != (u8)(i ^ 0x5A))
            break;
    CHECK(i == 256, "flash page write/read (first diff %d)", i);
    cmd[0] = 0x0B; cmd[4] = 0;
    bk_cmd(cmd, 5, in, 4);
    CHECK(in[0] == 0x5A && in[3] == (3 ^ 0x5A), "fast read");

    /* PAGE PROGRAM only clears bits. */
    bk_simple(0x06);
    cmd[0] = 0x02; cmd[1] = 0x01; cmd[2] = 0x23; cmd[3] = 0x00; cmd[4] = 0x0F; cmd[5] = 0xF0;
    bk_cmd(cmd, 6, NULL, 0);
    cmd[0] = 0x03;
    bk_cmd(cmd, 4, in, 2);
    CHECK(in[0] == (0x5A & 0x0F) && in[1] == ((1 ^ 0x5A) & 0xF0), "page program ANDs");

    /* No WREN: ignored. */
    cmd[0] = 0x0A; cmd[4] = 0x00;
    bk_cmd(cmd, 5, NULL, 0);
    cmd[0] = 0x03;
    bk_cmd(cmd, 4, in, 1);
    CHECK(in[0] == (0x5A & 0x0F), "write without WREN ignored");

    /* PAGE ERASE */
    bk_simple(0x06);
    cmd[0] = 0xDB; cmd[1] = 0x01; cmd[2] = 0x23; cmd[3] = 0x80;
    bk_cmd(cmd, 4, NULL, 0);
    cmd[0] = 0x03; cmd[3] = 0x00;
    bk_cmd(cmd, 4, in, 256);
    for (i = 0; i < 256; i++)
        if (in[i] != 0xFF)
            break;
    CHECK(i == 256, "page erase");

    /* SECTOR ERASE (64 KB) */
    bk_simple(0x06);
    cmd[0] = 0x0A; cmd[1] = 0x04; cmd[2] = 0xFF; cmd[3] = 0xF0; cmd[4] = 0x11;
    bk_cmd(cmd, 5, NULL, 0);
    bk_simple(0x06);
    cmd[0] = 0x0A; cmd[1] = 0x05; cmd[2] = 0x00; cmd[3] = 0x00; cmd[4] = 0x22;
    bk_cmd(cmd, 5, NULL, 0);
    bk_simple(0x06);
    cmd[0] = 0xD8; cmd[1] = 0x04; cmd[2] = 0x12; cmd[3] = 0x34;
    bk_cmd(cmd, 4, NULL, 0);
    cmd[0] = 0x03; cmd[1] = 0x04; cmd[2] = 0xFF; cmd[3] = 0xF0;
    bk_cmd(cmd, 4, in, 1);
    CHECK(in[0] == 0xFF, "sector erase");
    cmd[1] = 0x05; cmd[2] = 0x00; cmd[3] = 0x00;
    bk_cmd(cmd, 4, in, 1);
    CHECK(in[0] == 0x22, "next sector untouched");

    /* Persistence */
    bk_simple(0x06);
    cmd[0] = 0x0A; cmd[1] = 0x07; cmd[2] = 0xFF; cmd[3] = 0x00;
    for (i = 0; i < 16; i++)
        cmd[4 + i] = (u8)(0xC0 + i);
    bk_cmd(cmd, 20, NULL, 0);
    backup_flush();
    CHECK(file_size(path) == 0x80000, "flash file size %ld", file_size(path));
    backup_reset(path, BACKUP_FLASH_512K);
    cmd[0] = 0x03;
    bk_cmd(cmd, 4, in, 16);
    for (i = 0; i < 16; i++)
        CHECK(in[i] == 0xC0 + i, "flash persisted %d", i);
    cmd[1] = 0x05; cmd[2] = 0x00; cmd[3] = 0x00;
    bk_cmd(cmd, 4, in, 1);
    CHECK(in[0] == 0x22, "flash persisted (2)");

    /* Short file: padded with 0xFF. */
    {
        FILE *f = fopen(path, "wb");
        u8 buf[100];
        memset(buf, 0x11, sizeof(buf));
        if (f) {
            fwrite(buf, 1, sizeof(buf), f);
            fclose(f);
        }
        backup_reset(path, BACKUP_FLASH_512K);
        cmd[0] = 0x03; cmd[1] = 0; cmd[2] = 0; cmd[3] = 98;
        bk_cmd(cmd, 4, in, 4);
        CHECK(in[0] == 0x11 && in[1] == 0x11 && in[2] == 0xFF && in[3] == 0xFF, "short file padded");
        backup_flush();
        CHECK(file_size(path) == 100, "unchanged image is not rewritten");
    }
    backup_reset(NULL, 0);
    remove(path);
}

/* ---- Save states ---- */

static void snapshot_devices(HwState *s)
{
    sound_state(s);
    spi_state(s);
    rtc_state(s);
    backup_state(s);
    hw_state_end(s);
}

static void test_state(const char *dir)
{
    enum { N = 300 };
    char path[1024];
    static s16 a[2 * N], b[2 * N], drain[2 * 16384];
    HwState s, l;
    u8 cmd[8], in[4];
    u64 t0;
    int i, buffered;
    u32 under;

    /* a looping PCM16 sound mid-way, and an EEPROM with data in it */
    snd_setup();
    for (i = 0; i < 64; i++)
        ram_w16(0x02003000 + i * 2, (u16)((i * 7919) % 60001 - 30000));
    snd_start(0, 0x02003000, 0xFE80, 0, 32, 100 | CNT_PCM16 | CNT_LOOP | (64u << 16));
    snd_start(1, 0x02003000, 0xFF00, 8, 24, 90 | CNT_ADPCM | CNT_LOOP | (20u << 16));
    run_mixes(77);
    sound_stats(&buffered, &under);
    sound_pull(drain, buffered, 0);
    snprintf(path, sizeof(path), "%s/test_state.sav", dir);
    remove(path);
    backup_reset(path, BACKUP_EEPROM_64K);
    bk_simple(0x06);
    cmd[0] = 0x02; cmd[1] = 0x01; cmd[2] = 0x00; cmd[3] = 0x5A;
    bk_cmd(cmd, 4, NULL, 0);

    t0 = g_now;
    hw_state_init_save(&s);
    snapshot_devices(&s);
    CHECK(!s.error, "save: %s", s.message);

    run_mixes(N);
    CHECK(sound_pull(a, N, 0) == N, "pull after save");

    /* change everything, then go back */
    bk_simple(0x06);
    cmd[3] = 0xA5;
    bk_cmd(cmd, 4, NULL, 0);
    sound_reset();
    spi_reset();
    rtc_reset();
    g_now = t0;
    hw_state_init_load(&l, s.buf, s.size);
    snapshot_devices(&l);
    CHECK(!l.error, "load: %s", l.message);
    hw_state_free(&l);

    run_mixes(N);
    CHECK(sound_pull(b, N, 0) == N, "pull after load");
    CHECK(memcmp(a, b, sizeof a) == 0, "sound continues identically after a load");
    cmd[0] = 0x03;
    bk_cmd(cmd, 3, in, 1);
    CHECK(in[0] == 0x5A, "backup contents restored (0x%02X)", in[0]);

    /* a block from a build with other struct sizes is refused, not misread */
    hw_state_init_load(&l, s.buf, s.size);
    {
        u32 len;
        memcpy(&len, l.buf + 8, 4);
        len += 4;
        memcpy(l.buf + 8, &len, 4);
    }
    snapshot_devices(&l);
    CHECK(l.error, "size mismatch detected");
    hw_state_free(&l);
    hw_state_init_load(&l, s.buf, s.size);
    l.buf[0] ^= 0x20;
    snapshot_devices(&l);
    CHECK(l.error && strstr(l.message, "expected block"), "wrong block detected: %s", l.message);
    hw_state_free(&l);
    hw_state_init_load(&l, s.buf, s.size / 2);
    snapshot_devices(&l);
    CHECK(l.error, "truncated snapshot detected");
    hw_state_free(&l);

    hw_state_free(&s);
    backup_reset(NULL, BACKUP_EEPROM_64K);
    remove(path);
}

int main(int argc, char **argv)
{
    const char *dir = argc > 1 ? argv[1] : NULL;
    if (!dir)
        dir = getenv("TMPDIR");
    if (!dir)
        dir = getenv("TEMP");
    if (!dir)
        dir = ".";

    test_pcm16();
    test_pcm8_volume();
    test_adpcm();
    test_psg();
    test_resample();
    test_capture();
    test_firmware();
    test_touch();
    test_rtc();
    test_eeprom(dir);
    test_flash(dir);
    test_state(dir);

    printf("%d checks, %d failed\n", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
