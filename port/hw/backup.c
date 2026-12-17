/* The cartridge's backup memory (EEPROM or flash, over AUXSPI). Writes are instant.
 * backup_flush() saves changes to a file, or through the hooks below. */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "hw.h"
#include "state.h"

/* 512-byte EEPROM: one address byte, A8 in bit 3 of the command. Not in hw.h's list. */
#ifndef BACKUP_EEPROM_512B
#define BACKUP_EEPROM_512B 7
#endif

#define ST_WIP 0x01
#define ST_WEL 0x02

static u8 *s_mem;
static u32 s_size;
static u32 s_page;
static int s_addrBytes;
static BOOL s_flash;
static int s_type;
static char *s_path;
static BOOL s_dirty;

static BOOL s_selected;
static int s_pos;   /* bytes received in the current command */
static u8 s_cmd;
static u32 s_addr;
static u8 s_status; /* EEPROM: bits 2-3 block protect, 7 SRWD; both: bit 1 WEL */
static BOOL s_modified; /* memory changed during this command */

/* Goes up by one for each byte of the image that changes. A host that reads the image from
 * another thread (the Dreamcast's memory card writer) knows its copy is consistent if the
 * count did not change meanwhile. */
volatile u32 backup_serial;

static BOOL is_write_cmd(u8 cmd)
{
    if (s_flash)
        return cmd == 0x02 || cmd == 0x0A || cmd == 0xDB || cmd == 0xD8 || cmd == 0xC7;
    if (s_type == BACKUP_EEPROM_512B)
        return (cmd & 0xF7) == 0x02 || cmd == 0x01;
    return cmd == 0x02 || cmd == 0x01;
}

static u8 eeprom_byte(u8 v, int pos)
{
    u8 cmd = s_cmd;
    if (s_type == BACKUP_EEPROM_512B && ((cmd & 0xF7) == 0x02 || (cmd & 0xF7) == 0x03))
        cmd &= 0xF7;
    if ((cmd == 0x02 || cmd == 0x03) && pos <= s_addrBytes) {
        if (s_type == BACKUP_EEPROM_512B)
            s_addr = ((u32)(s_cmd & 0x08) << 5) | v; /* A8 comes from the command */
        else
            s_addr = (s_addr << 8) | v;
        if (pos == s_addrBytes)
            s_addr %= s_size;
        return 0xFF;
    }
    switch (cmd) {
    case 0x05: /* RDSR */
        return s_status;
    case 0x01: /* WRSR */
        if (pos == 1 && (s_status & ST_WEL))
            s_status = (u8)((s_status & 0x03) | (v & 0x8C));
        return 0xFF;
    case 0x03: { /* READ: continues through the whole array */
        u8 r = s_mem[s_addr];
        s_addr = (s_addr + 1) % s_size;
        return r;
    }
    case 0x02: /* WRITE: wraps within the page */
        if (s_status & ST_WEL) {
            if (s_mem[s_addr] != v) {
                s_mem[s_addr] = v;
                s_modified = TRUE;
                backup_serial++;
            }
            s_addr = (s_addr & ~(s_page - 1)) | ((s_addr + 1) & (s_page - 1));
        }
        return 0xFF;
    default:
        return 0xFF;
    }
}

static u8 flash_byte(u8 v, int pos)
{
    switch (s_cmd) {
    case 0x05: /* RDSR */
        return s_status;
    case 0x9F: { /* RDID: manufacturer ST, memory type, capacity (log2 bytes) */
        u8 cap = s_size == 0x40000 ? 0x12 : s_size == 0x80000 ? 0x13 : 0x14;
        return pos == 1 ? 0x20 : pos == 2 ? 0x40 : pos == 3 ? cap : 0xFF;
    }
    case 0x03: /* READ */
    case 0x0B: /* FAST READ (one dummy byte) */
        if (pos <= 3) {
            s_addr = (s_addr << 8) | v;
            return 0xFF;
        }
        if (s_cmd == 0x0B && pos == 4)
            return 0xFF;
        {
            u8 r = s_mem[s_addr % s_size];
            s_addr = (s_addr + 1) % s_size;
            return r;
        }
    case 0x02: /* PAGE PROGRAM: can only clear bits */
    case 0x0A: /* PAGE WRITE: erase + program */
        if (pos <= 3) {
            s_addr = (s_addr << 8) | v;
            if (pos == 3)
                s_addr %= s_size;
            return 0xFF;
        }
        if (s_status & ST_WEL) {
            u8 nv = s_cmd == 0x02 ? (u8)(s_mem[s_addr] & v) : v;
            if (s_mem[s_addr] != nv) {
                s_mem[s_addr] = nv;
                s_modified = TRUE;
                backup_serial++;
            }
            s_addr = (s_addr & ~0xFFu) | ((s_addr + 1) & 0xFF);
        }
        return 0xFF;
    case 0xDB: /* PAGE ERASE */
    case 0xD8: /* SECTOR ERASE */
        if (pos <= 3)
            s_addr = (s_addr << 8) | v;
        return 0xFF;
    default:
        return 0xFF;
    }
}

static void erase(u32 start, u32 n)
{
    u32 i;
    start %= s_size;
    if (start + n > s_size)
        n = s_size - start;
    for (i = 0; i < n; i++) {
        if (s_mem[start + i] != 0xFF) {
            s_mem[start + i] = 0xFF;
            s_modified = TRUE;
            backup_serial++;
        }
    }
}

u8 backup_spi_transfer(u8 val, BOOL hold)
{
    u8 r = 0xFF;
    if (s_mem) {
        if (!s_selected) {
            s_selected = TRUE;
            s_pos = 0;
            s_addr = 0;
            s_modified = FALSE;
        }
        if (s_pos == 0) {
            s_cmd = val;
            if (val == 0x06)
                s_status |= ST_WEL;
            else if (val == 0x04)
                s_status &= (u8)~ST_WEL;
        } else if (s_flash) {
            r = flash_byte(val, s_pos);
        } else {
            r = eeprom_byte(val, s_pos);
        }
        s_pos++;
    }
    if (!hold)
        backup_spi_deselect();
    return r;
}

void backup_spi_deselect(void)
{
    if (!s_selected)
        return;
    s_selected = FALSE;
    if (s_flash && (s_status & ST_WEL)) {
        if (s_cmd == 0xDB && s_pos >= 4)
            erase(s_addr & ~0xFFu, 0x100);
        else if (s_cmd == 0xD8 && s_pos >= 4)
            erase(s_addr & ~0xFFFFu, 0x10000);
        else if (s_cmd == 0xC7 && s_pos >= 1)
            erase(0, s_size);
    }
    if (s_pos >= 1 && is_write_cmd(s_cmd))
        s_status &= (u8)~ST_WEL;
    if (s_modified)
        s_dirty = TRUE;
    s_modified = FALSE;
    s_pos = 0;
}

static BOOL save_file(void)
{
    FILE *f;
    size_t n = strlen(s_path);
    char *tmp = (char *)malloc(n + 5);
    BOOL ok;
    if (!tmp)
        return FALSE;
    memcpy(tmp, s_path, n);
    memcpy(tmp + n, ".tmp", 5);
    f = fopen(tmp, "wb");
    if (f) {
        ok = fwrite(s_mem, 1, s_size, f) == s_size;
        ok = (fclose(f) == 0) && ok;
        if (ok) {
            remove(s_path);
            ok = rename(tmp, s_path) == 0;
        } else {
            remove(tmp);
        }
    } else {
        ok = FALSE;
    }
    free(tmp);
    if (!ok) { /* fall back to writing in place */
        f = fopen(s_path, "wb");
        if (!f)
            return FALSE;
        ok = fwrite(s_mem, 1, s_size, f) == s_size;
        ok = (fclose(f) == 0) && ok;
    }
    return ok;
}

/* For a host that stores the save itself (the Dreamcast's VMU, port/dc/dc_vmu.c):
 * - backup_load_hook fills a new chip's image when there is no file. FALSE: nothing to load.
 * - backup_saved_hook gets the image after each change. It stays valid until the next
 *   backup_reset. */
BOOL (*backup_load_hook)(u8 *mem, u32 size);
void (*backup_saved_hook)(const u8 *mem, u32 size);

void backup_flush(void)
{
    if (!s_dirty || !s_mem || s_selected)
        return;
    if (s_path ? !save_file() : !backup_saved_hook)
        return;
    s_dirty = FALSE;
    if (backup_saved_hook) backup_saved_hook(s_mem, s_size);
}

void backup_reset(const char *savePath, int type)
{
    /* Persist the previous image before switching. */
    if (s_dirty && s_mem && s_path) {
        s_selected = FALSE;
        save_file();
    }
    free(s_mem);
    free(s_path);
    s_mem = NULL;
    s_path = NULL;
    s_dirty = FALSE;
    s_selected = FALSE;
    s_pos = 0;
    s_cmd = 0;
    s_addr = 0;
    s_status = 0;
    s_modified = FALSE;
    s_type = type;
    s_flash = FALSE;
    s_page = 0x100;

    switch (type) {
    case BACKUP_EEPROM_512B: s_size = 0x200; s_addrBytes = 1; s_page = 16; break;
    case BACKUP_EEPROM_8K: s_size = 0x2000; s_addrBytes = 2; s_page = 32; break;
    case BACKUP_EEPROM_64K: s_size = 0x10000; s_addrBytes = 2; s_page = 128; break;
    case BACKUP_EEPROM_128K: s_size = 0x20000; s_addrBytes = 3; s_page = 256; break;
    case BACKUP_FLASH_256K: s_size = 0x40000; s_addrBytes = 3; s_flash = TRUE; break;
    case BACKUP_FLASH_512K: s_size = 0x80000; s_addrBytes = 3; s_flash = TRUE; break;
    case BACKUP_FLASH_1M: s_size = 0x100000; s_addrBytes = 3; s_flash = TRUE; break;
    default: s_size = 0; return; /* no backup chip */
    }

    s_mem = (u8 *)malloc(s_size);
    if (!s_mem) {
        s_size = 0;
        return;
    }
    memset(s_mem, 0xFF, s_size);

    if (savePath && savePath[0]) {
        FILE *f;
        size_t n = strlen(savePath);
        s_path = (char *)malloc(n + 1);
        if (s_path)
            memcpy(s_path, savePath, n + 1);
        f = fopen(savePath, "rb");
        if (f) {
            /* Shorter files are padded with 0xFF, longer ones truncated on the next save. */
            size_t got = fread(s_mem, 1, s_size, f);
            (void)got;
            fclose(f);
        }
    } else if (backup_load_hook && !backup_load_hook(s_mem, s_size)) {
        memset(s_mem, 0xFF, s_size);
    }
}

/* The chip's contents and its command state. Loading replaces the contents in memory; the
 * save file follows the next time the game writes to the chip. */
void backup_state(HwState *s)
{
    u32 size = s_size;
    s32 type = s_type;
    hw_state_section(s, "backup");
    HW_STATE_VAL(s, type);
    HW_STATE_VAL(s, size);
    if (s->loading && (type != s_type || size != s_size)) {
        hw_state_fail(s, "snapshot was made with another save type (--save-type)");
        return;
    }
    if (s_size) hw_state_bytes(s, s_mem, s_size);
    HW_STATE_VAL(s, s_selected);
    HW_STATE_VAL(s, s_pos);
    HW_STATE_VAL(s, s_cmd);
    HW_STATE_VAL(s, s_addr);
    HW_STATE_VAL(s, s_status);
    HW_STATE_VAL(s, s_modified);
}
