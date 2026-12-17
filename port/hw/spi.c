/* The ARM7's SPI bus (0x040001C0, 0x040001C2): power management, firmware flash (made up here)
 * and the touch screen. Transfers are instant. */

#include <string.h>
#include "hw.h"
#include "state.h"

#define SPI_DEV_PM 0
#define SPI_DEV_FW 1
#define SPI_DEV_TSC 2

#define FW_SIZE 0x40000u
#define FW_USER0 0x3FE00u
#define FW_USER1 0x3FF00u

/* Touch screen calibration stored in the user settings; the TSC model inverts it. */
#define CAL_ADC_X1 0x02DF
#define CAL_ADC_Y1 0x032C
#define CAL_SCR_X1 0x20
#define CAL_SCR_Y1 0x20
#define CAL_ADC_X2 0x0D3B
#define CAL_ADC_Y2 0x0CE7
#define CAL_SCR_X2 0xE0
#define CAL_SCR_Y2 0xA0

static u16 s_cnt;
static u8 s_data;
static int s_sel = -1; /* selected device, -1 = none */

/* Power management */
static u8 s_pmRegs[5];
static int s_pmPos;
static u8 s_pmCmd;

/* Firmware flash */
static u8 s_fw[FW_SIZE];
static BOOL s_fwBuilt;
static int s_fwPos;
static u8 s_fwCmd;
static u32 s_fwAddr;
static u8 s_fwStatus; /* bit 1 = WEL */

/* Touch screen controller: 16-bit output shift register */
static u16 s_tscOut;

/* ---- Firmware image ---- */

static u16 crc16(u16 crc, const u8 *p, u32 n)
{
    u32 i;
    int b;
    for (i = 0; i < n; i++) {
        crc ^= p[i];
        for (b = 0; b < 8; b++)
            crc = (crc & 1) ? (u16)((crc >> 1) ^ 0xA001) : (u16)(crc >> 1);
    }
    return crc;
}

static void put16(u8 *p, u16 v)
{
    p[0] = (u8)v;
    p[1] = (u8)(v >> 8);
}

static u16 get16(const u8 *p)
{
    return (u16)(p[0] | (p[1] << 8));
}

static void build_user_settings(u8 *u, u16 counter)
{
    static const char nick[] = "Player";
    int i;
    memset(u, 0, 0x100);
    put16(u + 0x00, 5);  /* version */
    u[0x02] = 0;         /* favorite color */
    u[0x03] = 1;         /* birthday month */
    u[0x04] = 1;         /* birthday day */
    for (i = 0; nick[i]; i++)
        put16(u + 0x06 + i * 2, (u16)nick[i]);
    put16(u + 0x1A, (u16)i);
    put16(u + 0x50, 0);  /* message length */
    u[0x52] = 0;         /* alarm hour */
    u[0x53] = 0;         /* alarm minute */
    u[0x56] = 0;         /* alarm off */
    put16(u + 0x58, CAL_ADC_X1);
    put16(u + 0x5A, CAL_ADC_Y1);
    u[0x5C] = CAL_SCR_X1;
    u[0x5D] = CAL_SCR_Y1;
    put16(u + 0x5E, CAL_ADC_X2);
    put16(u + 0x60, CAL_ADC_Y2);
    u[0x62] = CAL_SCR_X2;
    u[0x63] = CAL_SCR_Y2;
    /* Language English; bits 10, 11, 13, 14, 15 = settings present (no first-boot prompts). */
    put16(u + 0x64, 0xEC01);
    u[0x66] = 10;        /* year the clock was last set (2000 + N) */
    memset(u + 0x6C, 0xFF, 4);
    put16(u + 0x70, counter);
    put16(u + 0x72, crc16(0xFFFF, u, 0x70));
    memset(u + 0x74, 0xFF, 0x8C);
}

static void build_firmware(void)
{
    u8 *h = s_fw;
    memset(s_fw, 0xFF, FW_SIZE);
    memset(h, 0, 0x200);
    memcpy(h + 0x08, "MACP", 4);
    h[0x18] = 0x00; /* build minute, hour, day, month, year */
    h[0x19] = 0x12;
    h[0x1A] = 0x01;
    h[0x1B] = 0x01;
    h[0x1C] = 0x05;
    h[0x1D] = 0xFF; /* console type: Nintendo DS */
    put16(h + 0x1E, 0xFFFF);
    put16(h + 0x20, (u16)(FW_USER0 / 8));
    put16(h + 0x22, 0x7EC0);
    put16(h + 0x24, 0x7E40);
    put16(h + 0x28, 0xFFFF);

    /* Wifi configuration: length, MAC address, enabled channels, CRC (initial 0). */
    put16(h + 0x2C, 0x138);
    h[0x36] = 0x00;
    h[0x37] = 0x09;
    h[0x38] = 0xBF;
    h[0x39] = 0x12;
    h[0x3A] = 0x34;
    h[0x3B] = 0x56;
    put16(h + 0x3C, 0x3FFE);
    put16(h + 0x3E, 0xFFFF);
    h[0x40] = 0x02; /* RF chip type */
    h[0x41] = 0x18;
    h[0x42] = 0x0C;
    h[0x43] = 0x01;
    put16(h + 0x2A, crc16(0x0000, h + 0x2C, 0x138));

    build_user_settings(s_fw + FW_USER0, 1);
    build_user_settings(s_fw + FW_USER1, 2);
    s_fwBuilt = TRUE;
}

static BOOL user_valid(const u8 *u)
{
    return get16(u + 0x72) == crc16(0xFFFF, u, 0x70) && get16(u + 0x70) < 0x80;
}

void spi_firmware_user_settings(u8 out[0x70])
{
    const u8 *a, *b, *pick;
    if (!s_fwBuilt)
        build_firmware();
    a = s_fw + FW_USER0;
    b = s_fw + FW_USER1;
    if (user_valid(a) && user_valid(b))
        pick = ((get16(b + 0x70) - get16(a + 0x70)) & 0x7F) == 1 ? b : a;
    else if (user_valid(b))
        pick = b;
    else
        pick = a;
    memcpy(out, pick, 0x70);
}

/* ---- Power management ---- */

static u8 pm_xfer(u8 v)
{
    int idx = s_pmCmd & 0x7F;
    u8 r = 0;
    if (s_pmPos == 0) {
        s_pmCmd = v;
        s_pmPos = 1;
        return 0;
    }
    if (s_pmCmd & 0x80) {
        r = idx < 5 ? s_pmRegs[idx] : 0;
    } else if (idx < 5 && idx != 1) { /* register 1 (battery) is read-only */
        s_pmRegs[idx] = v;
    }
    s_pmPos++;
    return r;
}

/* ---- Firmware flash ---- */

static u8 fw_xfer(u8 v)
{
    u8 r = 0;
    int pos = s_fwPos++;
    if (pos == 0) {
        s_fwCmd = v;
        s_fwAddr = 0;
        if (v == 0x06)
            s_fwStatus |= 2;
        else if (v == 0x04)
            s_fwStatus &= (u8)~2;
        return 0;
    }
    switch (s_fwCmd) {
    case 0x03: /* READ */
    case 0x0B: /* FAST READ (one dummy byte) */
        if (pos <= 3) {
            s_fwAddr = (s_fwAddr << 8) | v;
        } else if (s_fwCmd == 0x03 || pos > 4) {
            r = s_fw[s_fwAddr & (FW_SIZE - 1)];
            s_fwAddr++;
        }
        break;
    case 0x05: /* RDSR */
        r = s_fwStatus;
        break;
    case 0x9F: { /* RDID: ST M45PE20 */
        static const u8 id[3] = { 0x20, 0x40, 0x12 };
        r = pos <= 3 ? id[pos - 1] : 0xFF;
        break;
    }
    case 0x02: /* PAGE PROGRAM */
    case 0x0A: /* PAGE WRITE */
        if (pos <= 3) {
            s_fwAddr = (s_fwAddr << 8) | v;
        } else if (s_fwStatus & 2) {
            u32 a = s_fwAddr & (FW_SIZE - 1);
            s_fw[a] = s_fwCmd == 0x02 ? (u8)(s_fw[a] & v) : v;
            s_fwAddr = (s_fwAddr & ~0xFFu) | ((s_fwAddr + 1) & 0xFF);
        }
        break;
    case 0xDB: /* PAGE ERASE */
    case 0xD8: /* SECTOR ERASE */
        if (pos <= 3)
            s_fwAddr = (s_fwAddr << 8) | v;
        break;
    default:
        r = 0xFF;
        break;
    }
    return r;
}

static void fw_deselect(void)
{
    if (s_fwPos >= 4 && (s_fwStatus & 2)) {
        u32 a = s_fwAddr & (FW_SIZE - 1);
        if (s_fwCmd == 0xDB)
            memset(s_fw + (a & ~0xFFu), 0xFF, 0x100);
        else if (s_fwCmd == 0xD8)
            memset(s_fw + (a & ~0xFFFFu), 0xFF, 0x10000);
    }
    if (s_fwPos >= 1 && (s_fwCmd == 0x02 || s_fwCmd == 0x0A || s_fwCmd == 0xDB || s_fwCmd == 0xD8))
        s_fwStatus &= (u8)~2;
    s_fwPos = 0;
}

/* ---- Touch screen (TSC2046) ---- */

static int round_div(int num, int den)
{
    if (den < 0) {
        num = -num;
        den = -den;
    }
    return num >= 0 ? (num + den / 2) / den : -((-num + den / 2) / den);
}

static int clamp_adc(int v)
{
    return v < 0 ? 0 : v > 0xFFF ? 0xFFF : v;
}

/* Inverse of the firmware calibration: screen pixel -> raw 12-bit ADC value. */
static int tsc_adc_x(int px)
{
    return clamp_adc(CAL_ADC_X1 + round_div((px - CAL_SCR_X1) * (CAL_ADC_X2 - CAL_ADC_X1),
                                            CAL_SCR_X2 - CAL_SCR_X1));
}

static int tsc_adc_y(int py)
{
    return clamp_adc(CAL_ADC_Y1 + round_div((py - CAL_SCR_Y1) * (CAL_ADC_Y2 - CAL_ADC_Y1),
                                            CAL_SCR_Y2 - CAL_SCR_Y1));
}

static int tsc_sample(int channel)
{
    BOOL down = hw_input.penDown;
    int x = hw_input.penX, y = hw_input.penY;
    if (x < 0) x = 0;
    if (x > 255) x = 255;
    if (y < 0) y = 0;
    if (y > 191) y = 191;
    switch (channel) {
    case 0: return 0x700;                         /* TEMP0 */
    case 1: return down ? tsc_adc_y(y) : 0xFFF;   /* Y */
    case 2: return 0xC00;                         /* battery */
    case 3: return down ? 0x200 : 0;              /* Z1 */
    case 4: return down ? 0xA00 : 0xFFF;          /* Z2 */
    case 5: return down ? tsc_adc_x(x) : 0;       /* X */
    case 6: return 0x800;                         /* AUX (microphone, silence) */
    default: return 0x78F;                        /* TEMP1 */
    }
}

static u8 tsc_xfer(u8 v)
{
    u8 r = (u8)(s_tscOut >> 8);
    s_tscOut = (u16)(s_tscOut << 8);
    if (v & 0x80) { /* control byte: start bit set */
        int val = tsc_sample((v >> 4) & 7);
        if (v & 0x08) /* 8-bit mode */
            s_tscOut = (u16)((val >> 4) << 7);
        else
            s_tscOut = (u16)(val << 3);
    }
    return r;
}

/* ---- Bus ---- */

static void deselect(void)
{
    switch (s_sel) {
    case SPI_DEV_PM: s_pmPos = 0; break;
    case SPI_DEV_FW: fw_deselect(); break;
    case SPI_DEV_TSC: s_tscOut = 0; break;
    default: break;
    }
    s_sel = -1;
}

static void transfer(u8 v)
{
    int dev = (s_cnt >> 8) & 3;
    u8 r;
    if (!(s_cnt & 0x8000))
        return;
    if (s_sel != dev) {
        deselect();
        s_sel = dev;
        if (dev == SPI_DEV_PM)
            s_pmPos = 0;
        else if (dev == SPI_DEV_FW)
            s_fwPos = 0;
    }
    switch (dev) {
    case SPI_DEV_PM: r = pm_xfer(v); break;
    case SPI_DEV_FW: r = fw_xfer(v); break;
    case SPI_DEV_TSC: r = tsc_xfer(v); break;
    default: r = 0xFF; break;
    }
    s_data = r;
    if (!(s_cnt & 0x0800))
        deselect();
    if (s_cnt & 0x4000)
        hw_irq_raise(HW_ARM7, IRQ_SPI);
}

void spi_reset(void)
{
    s_cnt = 0;
    s_data = 0;
    s_sel = -1;
    s_pmRegs[0] = 0x0D; /* sound amplifier on, both backlights on */
    s_pmRegs[1] = 0x00; /* battery OK */
    s_pmRegs[2] = 0x00; /* microphone amplifier off */
    s_pmRegs[3] = 0x00;
    s_pmRegs[4] = 0x03;
    s_pmPos = 0;
    s_pmCmd = 0;
    build_firmware();
    s_fwPos = 0;
    s_fwCmd = 0;
    s_fwAddr = 0;
    s_fwStatus = 0;
    s_tscOut = 0;
}

u32 spi_read32(u32 addr)
{
    (void)addr;
    return (u32)(s_cnt & 0xCF03) | ((u32)s_data << 16);
}

void spi_write32(u32 addr, u32 val, u32 mask)
{
    (void)addr;
    if (mask & 0xFFFF) {
        u16 m = (u16)(mask & 0xCF03); /* bit 7 (busy) is read-only */
        s_cnt = (u16)((s_cnt & ~m) | (val & m));
        /* Disabling the bus or switching devices releases chip select. */
        if (s_sel >= 0 && (!(s_cnt & 0x8000) || ((s_cnt >> 8) & 3) != s_sel))
            deselect();
    }
    if (mask & 0x00FF0000)
        transfer((u8)(val >> 16));
}

void spi_state(HwState *s)
{
    hw_state_section(s, "spi");
    HW_STATE_VAL(s, s_cnt);
    HW_STATE_VAL(s, s_data);
    HW_STATE_VAL(s, s_sel);
    HW_STATE_VAL(s, s_pmRegs);
    HW_STATE_VAL(s, s_pmPos);
    HW_STATE_VAL(s, s_pmCmd);
    HW_STATE_VAL(s, s_fw);
    HW_STATE_VAL(s, s_fwBuilt);
    HW_STATE_VAL(s, s_fwPos);
    HW_STATE_VAL(s, s_fwCmd);
    HW_STATE_VAL(s, s_fwAddr);
    HW_STATE_VAL(s, s_fwStatus);
    HW_STATE_VAL(s, s_tscOut);
}
