/*
 * RTC (Seiko S-35180) behind the ARM7's serial port at 0x04000138.
 *
 * Register bits: 0 SIO, 1 SCK, 2 CS, 4-6 direction (1 = the CPU drives the line). A transfer starts
 * when CS goes high. Input is latched on SCK's rising edge, output changes on the falling one. The
 * command byte is 0110 + 3 command bits + R/W (1 = read); parameters are sent LSB first.
 * Commands: 0 status 1, 1 status 2, 2 date+time (7 bytes), 3 time (3 bytes), 4 INT1 / alarm 1, 5
 * INT2 / alarm 2, 6 clock adjust, 7 free register.
 * The time is the host's, plus an offset once the game sets it.
 */

#include <string.h>
#include <stdlib.h>
#include <time.h>
#include "hw.h"
#include "state.h"

enum { ST_IDLE, ST_CMD, ST_WRITE, ST_READ, ST_IGNORE };

static u16 s_reg;
static BOOL s_cs, s_sck;
static int s_state;
static u8 s_cmdBits;   /* command bits in arrival order (bit i = i-th bit received) */
static int s_bitCount; /* bits received or sent in the current phase */
static int s_cmd;
static u8 s_buf[8];
static int s_len;
static u8 s_sioOut;

static u8 s_stat1, s_stat2;
static u8 s_int1[3], s_int2[3];
static u8 s_adjust, s_free;
static long s_offset; /* seconds added to the host clock */

static u8 to_bcd(int v)
{
    return (u8)(((v / 10) << 4) | (v % 10));
}

static int from_bcd(u8 v)
{
    return (v >> 4) * 10 + (v & 0xF);
}

static void host_time(struct tm *out)
{
    /* RH_FIXED_TIME=<unix seconds>: clock starts there and follows emulated time, so test
     * runs are repeatable */
    static int init;
    static const char *fixed;
    if (!init) { fixed = getenv("RH_FIXED_TIME"); init = 1; }
    time_t t = fixed ? (time_t)strtoll(fixed, NULL, 10) + (time_t)(hw_now() / HW_CLOCK_HZ) + s_offset
                     : time(NULL) + s_offset;
    struct tm *lt = localtime(&t);
    if (lt)
        *out = *lt;
    else
        memset(out, 0, sizeof(*out));
}

static u8 hour_byte(int hour)
{
    u8 pm = hour >= 12 ? 0x40 : 0;
    if (s_stat1 & 0x02) /* 24-hour mode; the PM flag is still reported */
        return (u8)(to_bcd(hour) | pm);
    return (u8)(to_bcd(hour % 12) | pm);
}

static int parse_hour(u8 b)
{
    int h = from_bcd(b & 0x3F);
    if (!(s_stat1 & 0x02)) {
        h %= 12;
        if (b & 0x40)
            h += 12;
    }
    return h;
}

static void fill_time(u8 *p, const struct tm *t)
{
    p[0] = hour_byte(t->tm_hour);
    p[1] = to_bcd(t->tm_min);
    p[2] = to_bcd(t->tm_sec);
}

static void set_clock(const struct tm *want)
{
    struct tm t = *want;
    time_t target, now;
    t.tm_isdst = -1;
    target = mktime(&t);
    now = time(NULL);
    if (target != (time_t)-1)
        s_offset = (long)(target - now);
}

static void prepare_read(void)
{
    struct tm t;
    memset(s_buf, 0, sizeof(s_buf));
    s_len = 1;
    switch (s_cmd) {
    case 0:
        s_buf[0] = s_stat1;
        s_stat1 &= (u8)~0xF0; /* INT flags, BLD and POC clear on read */
        break;
    case 1:
        s_buf[0] = s_stat2;
        break;
    case 2:
        host_time(&t);
        s_buf[0] = to_bcd((t.tm_year + 1900) % 100);
        s_buf[1] = to_bcd(t.tm_mon + 1);
        s_buf[2] = to_bcd(t.tm_mday);
        s_buf[3] = (u8)t.tm_wday;
        fill_time(s_buf + 4, &t);
        s_len = 7;
        break;
    case 3:
        host_time(&t);
        fill_time(s_buf, &t);
        s_len = 3;
        break;
    case 4:
        memcpy(s_buf, s_int1, 3);
        s_len = 3;
        break;
    case 5:
        memcpy(s_buf, s_int2, 3);
        s_len = 3;
        break;
    case 6:
        s_buf[0] = s_adjust;
        break;
    default:
        s_buf[0] = s_free;
        break;
    }
}

static int write_len(int cmd)
{
    switch (cmd) {
    case 2: return 7;
    case 3: case 4: case 5: return 3;
    default: return 1;
    }
}

static void reset_chip(void)
{
    s_stat1 &= 0x02;
    s_stat2 = 0;
    memset(s_int1, 0, sizeof(s_int1));
    memset(s_int2, 0, sizeof(s_int2));
    s_adjust = 0;
    s_free = 0;
}

/* A parameter byte has been received completely (index n). */
static void write_byte(int n)
{
    u8 v = s_buf[n];
    switch (s_cmd) {
    case 0:
        if (v & 0x01)
            reset_chip();
        s_stat1 = (u8)((s_stat1 & 0xF0) | (v & 0x0E));
        break;
    case 1:
        s_stat2 = v;
        break;
    case 4:
        s_int1[n] = v;
        break;
    case 5:
        s_int2[n] = v;
        break;
    case 6:
        s_adjust = v;
        break;
    case 7:
        s_free = v;
        break;
    case 2:
        if (n == 6) {
            struct tm t;
            memset(&t, 0, sizeof(t));
            t.tm_year = 100 + from_bcd(s_buf[0]);
            t.tm_mon = from_bcd(s_buf[1] & 0x1F) - 1;
            t.tm_mday = from_bcd(s_buf[2] & 0x3F);
            t.tm_hour = parse_hour(s_buf[4]);
            t.tm_min = from_bcd(s_buf[5] & 0x7F);
            t.tm_sec = from_bcd(s_buf[6] & 0x7F);
            set_clock(&t);
        }
        break;
    case 3:
        if (n == 2) {
            struct tm t;
            host_time(&t);
            t.tm_hour = parse_hour(s_buf[0]);
            t.tm_min = from_bcd(s_buf[1] & 0x7F);
            t.tm_sec = from_bcd(s_buf[2] & 0x7F);
            set_clock(&t);
        }
        break;
    default:
        break;
    }
}

static void decode_command(void)
{
    u8 a = s_cmdBits;
    int read;
    if ((a & 0x0F) == 0x06) {
        /* 0110 first (MSB-first command byte 0110CCCR) */
        s_cmd = ((a >> 4) & 1) << 2 | ((a >> 5) & 1) << 1 | ((a >> 6) & 1);
        read = (a >> 7) & 1;
    } else if ((a & 0xF0) == 0x60) {
        /* Same byte sent LSB first: R, then the command bits low to high, then 0110 */
        read = a & 1;
        s_cmd = (a >> 1) & 7;
    } else {
        s_state = ST_IGNORE;
        return;
    }
    s_bitCount = 0;
    if (read) {
        prepare_read();
        s_state = ST_READ;
    } else {
        memset(s_buf, 0, sizeof(s_buf));
        s_len = write_len(s_cmd);
        s_state = ST_WRITE;
    }
}

static void sck_rise(int sio)
{
    switch (s_state) {
    case ST_CMD:
        s_cmdBits |= (u8)(sio << s_bitCount);
        if (++s_bitCount == 8)
            decode_command();
        break;
    case ST_WRITE: {
        int n = s_bitCount >> 3;
        if (n < s_len) {
            s_buf[n] |= (u8)(sio << (s_bitCount & 7));
            if ((s_bitCount & 7) == 7)
                write_byte(n);
        }
        s_bitCount++;
        break;
    }
    case ST_READ:
        s_bitCount++;
        break;
    default:
        break;
    }
}

static void sck_fall(void)
{
    if (s_state == ST_READ) {
        int n = s_bitCount >> 3;
        s_sioOut = n < s_len ? (u8)((s_buf[n] >> (s_bitCount & 7)) & 1) : 0;
    }
}

void rtc_reset(void)
{
    s_reg = 0;
    s_cs = FALSE;
    s_sck = FALSE;
    s_state = ST_IDLE;
    s_cmdBits = 0;
    s_bitCount = 0;
    s_cmd = 0;
    s_len = 0;
    s_sioOut = 0;
    s_stat1 = 0x02; /* 24-hour mode, power OK */
    s_stat2 = 0;
    memset(s_int1, 0, sizeof(s_int1));
    memset(s_int2, 0, sizeof(s_int2));
    s_adjust = 0;
    s_free = 0;
    s_offset = 0;
}

u32 rtc_read32(u32 addr)
{
    u32 v = s_reg;
    (void)addr;
    if (!(s_reg & 0x10)) /* SIO is an input: the chip drives it */
        v = (v & ~1u) | (s_cs ? s_sioOut : 1u);
    return v;
}

void rtc_write32(u32 addr, u32 val, u32 mask)
{
    u16 m = (u16)(mask & 0xFFFF);
    u16 nv;
    BOOL cs, sck;
    (void)addr;
    if (!m)
        return;
    nv = (u16)((s_reg & ~m) | (val & m));
    cs = (nv & 0x04) != 0;
    sck = (nv & 0x02) != 0;

    if (!s_cs && cs) {
        s_state = ST_CMD;
        s_cmdBits = 0;
        s_bitCount = 0;
        s_sioOut = 0;
    } else if (s_cs && !cs) {
        s_state = ST_IDLE;
    } else if (cs) {
        if (s_sck && !sck)
            sck_fall();
        else if (!s_sck && sck)
            sck_rise((nv & 0x10) ? (nv & 1) : 0);
    }
    s_cs = cs;
    s_sck = sck;
    s_reg = nv;
}

void rtc_state(HwState *s)
{
    hw_state_section(s, "rtc");
    HW_STATE_VAL(s, s_reg);
    HW_STATE_VAL(s, s_cs);
    HW_STATE_VAL(s, s_sck);
    HW_STATE_VAL(s, s_state);
    HW_STATE_VAL(s, s_cmdBits);
    HW_STATE_VAL(s, s_bitCount);
    HW_STATE_VAL(s, s_cmd);
    HW_STATE_VAL(s, s_buf);
    HW_STATE_VAL(s, s_len);
    HW_STATE_VAL(s, s_sioOut);
    HW_STATE_VAL(s, s_stat1);
    HW_STATE_VAL(s, s_stat2);
    HW_STATE_VAL(s, s_int1);
    HW_STATE_VAL(s, s_int2);
    HW_STATE_VAL(s, s_adjust);
    HW_STATE_VAL(s, s_free);
    {
        s64 ofs = s_offset; /* long is 32 or 64 bit depending on the host */
        HW_STATE_VAL(s, ofs);
        s_offset = (long)ofs;
    }
}
