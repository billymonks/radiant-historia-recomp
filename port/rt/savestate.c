/* Save states: the whole machine between two frames. See docs/pc_runtime.md ("Save states"). */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef _arch_dreamcast
#include <malloc.h>
#endif

#include "rt_internal.h"

static const char k_magic[8] = {'R', 'H', 'S', 'T', 'A', 'T', 'E', 0};
#define STATE_VERSION 2 /* 2: presentation layers no longer saved */

/* Every part of the machine, in file order (after the 8-byte magic). */
static void machine_state(HwState *s, long *frame)
{
    s64 fr = *frame;
    u32 version = STATE_VERSION;
    hw_state_section(s, "header");
    HW_STATE_VAL(s, version);
    if (s->loading && version != STATE_VERSION) {
        hw_state_fail(s, "snapshot was written by another version of rh_pc");
        return;
    }
    HW_STATE_VAL(s, fr);
    *frame = (long)fr;
    cpu_state(s);
    sched_state(s);
    bus_state(s);
    io_state(s);
    vram_state(s);
    gpu2d_state(s);
    gpu3d_state(s);
    sound_state(s);
    spi_state(s);
    rtc_state(s);
    backup_state(s);
    hw_state_section(s, "end");
    hw_state_end(s);
}

/* Snapshot into memory (s must be freed by the caller). */
static BOOL capture(HwState *s, long frame, char *err, size_t errSize)
{
    const char *why = NULL;
    if (!rt_state_ready(&why)) {
        snprintf(err, errSize, "not at a safe point: %s", why);
        return FALSE;
    }
    char magic[8];
    memcpy(magic, k_magic, sizeof magic);
    hw_state_init_save(s);
    hw_state_bytes(s, magic, sizeof magic);
    machine_state(s, &frame);
    if (s->error) {
        snprintf(err, errSize, "%s", s->message);
        hw_state_free(s);
        return FALSE;
    }
    return TRUE;
}

static BOOL restore(const u8 *data, size_t size, long *frame, char *err, size_t errSize)
{
    HwState s;
    char magic[8];
    BOOL ok;
    hw_state_init_load(&s, data, size);
    hw_state_bytes(&s, magic, sizeof magic);
    if (!s.error && memcmp(magic, k_magic, sizeof magic) != 0) hw_state_fail(&s, "not an rh_pc save state");
    if (!s.error) machine_state(&s, frame);
    ok = !s.error;
    if (!ok) snprintf(err, errSize, "%s", s.message);
    hw_state_free(&s);
    return ok;
}

BOOL savestate_save(const char *path, long frame, char *err, size_t errSize)
{
    HwState s;
    FILE *f;
    BOOL ok;
    if (!capture(&s, frame, err, errSize)) return FALSE;
    f = fopen(path, "wb");
    if (!f) {
        snprintf(err, errSize, "cannot write %s", path);
        hw_state_free(&s);
        return FALSE;
    }
    ok = fwrite(s.buf, 1, s.size, f) == s.size;
    ok = (fclose(f) == 0) && ok;
    if (!ok) snprintf(err, errSize, "cannot write %s", path);
    hw_state_free(&s);
    return ok;
}

#ifdef RT_STATE_STREAM
/* With little memory (the Dreamcast) the snapshot is loaded straight from the file. There
 * is no room to keep the current machine as a backup, so a snapshot that fails half way is
 * fatal. */
BOOL savestate_load(const char *path, long *frame, char *err, size_t errSize)
{
    HwState s;
    char magic[8];
    FILE *f = fopen(path, "rb");
    long size;
    const char *why = NULL;
    char *buf = NULL;
    if (!f) {
        snprintf(err, errSize, "cannot open %s", path);
        return FALSE;
    }
#ifdef _arch_dreamcast
    /* A 32-byte aligned buffer of 32 KB lets each read be one DMA transfer. Through stdio's
     * own small buffer the disc is read sector by sector, which is many times slower. */
    buf = (char *)memalign(32, 32768);
    if (buf) setvbuf(f, buf, _IOFBF, 32768);
#endif
    if (!rt_state_ready(&why)) {
        fclose(f);
        free(buf);
        snprintf(err, errSize, "not at a safe point: %s", why);
        return FALSE;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    hw_state_init_load_file(&s, f, size > 0 ? (size_t)size : 0);
    hw_state_bytes(&s, magic, sizeof magic);
    if (!s.error && memcmp(magic, k_magic, sizeof magic) != 0) {
        fclose(f);
        free(buf);
        snprintf(err, errSize, "not an rh_pc save state");
        return FALSE;
    }
    if (!s.error) machine_state(&s, frame);
    fclose(f);
    free(buf);
    if (s.error) rt_fatal("save state: loading %s failed half way (%s)", path, s.message);
    return TRUE;
}
#else
/* TRUE if a snapshot is of another cartridge image than the one running: the checksums of the
 * header, which the DS keeps a copy of at the end of main RAM. */
static BOOL other_rom(const u8 *data, size_t size)
{
    size_t pos = sizeof k_magic;
    u8 now[2];
    while (pos + 12 <= size) {
        u32 len = data[pos + 8] | data[pos + 9] << 8 | data[pos + 10] << 16 | (u32)data[pos + 11] << 24;
        if (len > size - pos - 12) return FALSE;
        if (memcmp(data + pos, "memory\0", 8) == 0) {
            const u8 *h = data + pos + 12 + 0x3FFE00;
            if (len < 0x400000 || memcmp(h + 0xC, "BRJE", 4) != 0) return FALSE;
            boot_rom_read(now, 0x15E, 2);
            return memcmp(h + 0x15E, now, 2) != 0;
        }
        pos += 12 + (size_t)len;
    }
    return FALSE;
}

BOOL savestate_load(const char *path, long *frame, char *err, size_t errSize)
{
    HwState backup;
    FILE *f;
    u8 *data;
    long size;
    long backupFrame = *frame;
    BOOL ok;

    f = fopen(path, "rb");
    if (!f) {
        snprintf(err, errSize, "cannot open %s", path);
        return FALSE;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    data = size > 0 ? (u8 *)malloc((size_t)size) : NULL;
    if (!data || fread(data, 1, (size_t)size, f) != (size_t)size) {
        fclose(f);
        free(data);
        snprintf(err, errSize, "cannot read %s", path);
        return FALSE;
    }
    fclose(f);
    if (other_rom(data, (size_t)size)) {
        free(data);
        snprintf(err, errSize, "it is of another ROM");
        return FALSE;
    }

    /* Keep the current machine to go back to if the snapshot fails half way. That requires
     * it to be at a safe point too. */
    if (!capture(&backup, *frame, err, errSize)) {
        free(data);
        return FALSE;
    }
    ok = restore(data, (size_t)size, frame, err, errSize);
    free(data);
    if (!ok) {
        char err2[160];
        long fr = backupFrame;
        if (!restore(backup.buf, backup.size, &fr, err2, sizeof err2))
            rt_fatal("save state: loading failed (%s) and the previous state could not be restored (%s)", err, err2);
        *frame = backupFrame;
    }
    hw_state_free(&backup);
    return ok;
}
#endif
