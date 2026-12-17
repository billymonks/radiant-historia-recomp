/* Loads the cartridge image and sets up memory as the DS boot firmware leaves it. */
#include <stdio.h>
#include <stdlib.h>
#ifdef _arch_dreamcast
#include <malloc.h>
#endif

#include "rt_internal.h"
#include "port/platform.h"

static u32 rd32le(const u8 *p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24); }

#ifndef RT_ROM_STREAM
/* PC: the whole cartridge image is in memory. */
static u8 *g_rom;
static u32 g_romSize;

BOOL boot_load_rom(const char *path)
{
    FILE *f = fopen(path, "rb");
    long size;
    if (!f) return FALSE;
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (size < 0x8000) { fclose(f); return FALSE; }
    g_rom = (u8 *)malloc((size_t)size);
    if (!g_rom || fread(g_rom, 1, (size_t)size, f) != (size_t)size) { fclose(f); return FALSE; }
    fclose(f);
    g_romSize = (u32)size;
    io_card_set_rom(g_rom, g_romSize);
    if (memcmp(g_rom + 0x0C, "BRJE", 4) != 0) return FALSE;
#ifdef PORT_XBOX_BUTTONS
    xbox_buttons_build();
    xbox_buttons_apply(g_rom, 0, g_romSize);
#endif
    return TRUE;
}

void boot_rom_read(void *dst, u32 off, u32 len)
{
    u32 n = off < g_romSize ? (len < g_romSize - off ? len : g_romSize - off) : 0;
    memcpy(dst, g_rom + off, n);
    memset((u8 *)dst + n, 0xFF, len - n);
}
#else
/* RT_ROM_STREAM (Dreamcast): the image stays in its file and is read in blocks kept in a
 * small LRU cache. The game mostly reads its files front to back, a word at a time through
 * the card registers, so the last block hit is checked first. */
#ifndef RT_ROM_BLOCK_SHIFT
#define RT_ROM_BLOCK_SHIFT 15
#endif
#ifndef RT_ROM_BLOCKS
#define RT_ROM_BLOCKS 32
#endif
#define ROM_BLOCK (1u << RT_ROM_BLOCK_SHIFT)
static FILE *g_romFile;
static u32 g_romSize;
static u8 *g_romCache;
static u32 g_romTag[RT_ROM_BLOCKS]; /* block number + 1, 0 = empty */
static u32 g_romUse[RT_ROM_BLOCKS];
/* When a block read ahead for a stream was read (Platform_TicksNs), or 0. It is not replaced for
 * ROM_PIN_NS or until the game reaches it, or a load would push out the music's next blocks.
 * Music uses a block every 1.8 s and has two read ahead, hence five seconds. */
static u64 g_romPin[RT_ROM_BLOCKS];
#define ROM_PIN_NS 5000000000ull
static u32 g_romClock, g_romLast;
u32 boot_rom_misses;
u64 boot_rom_ns, boot_rom_max_ns; /* time spent reading blocks, and the longest read */

#ifdef _arch_dreamcast
#include <kos/thread.h>
/* RH_SEEK=MS imitates a real drive in an emulator: a block that does not follow the last
 * one read waits MS first. */
static u32 g_seekMs, g_loadLast = 0xFFFFFFFFu;
#endif

static void rom_load(u8 *p, u32 blk)
{
    u32 off = blk << RT_ROM_BLOCK_SHIFT, n = 0;
#ifdef _arch_dreamcast
    if (g_seekMs && blk != g_loadLast + 1) thd_sleep((int)g_seekMs);
    g_loadLast = blk;
#endif
    if (off < g_romSize && fseek(g_romFile, (long)off, SEEK_SET) == 0) n = (u32)fread(p, 1, ROM_BLOCK, g_romFile);
    memset(p + n, 0xFF, ROM_BLOCK - n);
#ifdef PORT_XBOX_BUTTONS
    xbox_buttons_apply(p, off, ROM_BLOCK);
#endif
}

static int rom_find(u32 blk)
{
    u32 i;
    for (i = 0; i < RT_ROM_BLOCKS; i++)
        if (g_romTag[i] == blk + 1) return (int)i;
    return -1;
}

static BOOL rom_pinned(u32 i, u64 now) { return g_romPin[i] && now - g_romPin[i] < ROM_PIN_NS; }

/* The least recently used block, except the one the game is reading from and pinned ones. */
static u32 rom_victim(void)
{
    u32 i, victim = RT_ROM_BLOCKS;
    u64 now = Platform_TicksNs();
    for (i = 0; i < RT_ROM_BLOCKS; i++)
        if (i != g_romLast && !rom_pinned(i, now) && (victim == RT_ROM_BLOCKS || g_romUse[i] < g_romUse[victim])) victim = i;
    if (victim == RT_ROM_BLOCKS) { /* everything is pinned: ignore the pins */
        victim = g_romLast ? 0 : 1;
        for (i = 0; i < RT_ROM_BLOCKS; i++)
            if (i != g_romLast && g_romUse[i] < g_romUse[victim]) victim = i;
    }
    g_romPin[victim] = 0;
    return victim;
}

#ifdef _arch_dreamcast
/* Read-ahead. A block takes 17 ms or more to read. When the game reaches a block whose
 * predecessor is in the cache, a thread reads the next one. The drive does one read at a time,
 * so a miss may have to wait for it. Hold the lock to touch the tags. g_romLast, the block the
 * game got last, is checked without the lock and never replaced by the reader. */
#include <kos/thread.h>
#include <kos/mutex.h>
#include <kos/cond.h>
static mutex_t g_raLock = MUTEX_INITIALIZER;
static condvar_t g_raCond = COND_INITIALIZER;
static u32 g_raWant; /* block + 1 the game is waiting for, 0 for none */
static u32 g_raBusy; /* block + 1 the reader is reading, 0 for none */
/* A stream's next blocks (rom_ahead) as block + 1, oldest first. They are kept apart from
 * g_raWant so that a load's requests cannot displace the music's. */
#define RA_STREAM 4
static u32 g_raStream[RA_STREAM];
static u32 g_raSecond; /* block + 1 of the second block of a file the game waited for */
static BOOL g_raOn;
static BOOL g_raStop; /* set by boot_rom_stop: the reader starts no more reads */
static BOOL g_raAhead2 = TRUE; /* RH_AHEAD2=0: do not read the block after one the game waited for */
u32 boot_rom_ahead;  /* blocks read ahead, for the readout */

static BOOL g_raChain; /* the reader should look at what usually follows the last jump (below) */
u32 boot_rom_guess;    /* blocks read on such a guess, for the readout */
static u32 next_guess(void);
static BOOL rom_in_run(u32 blk);

/* With the lock held: picks what the reader reads next and returns block + 1, or 0. The
 * order is the block the game waits for, a stream's next, the second block of a waited
 * file, then a guess. *kind is 0, 1, 2 or 3 accordingly. */
static u32 ra_pick(int *kind)
{
    u32 w;
    int k;
    if ((w = g_raWant) != 0) {
        g_raWant = 0;
        *kind = 0;
        return w;
    }
    if ((w = g_raStream[0]) != 0) {
        for (k = 0; k + 1 < RA_STREAM; k++) g_raStream[k] = g_raStream[k + 1];
        g_raStream[RA_STREAM - 1] = 0;
        *kind = 1;
        return w;
    }
    if ((w = g_raSecond) != 0) {
        g_raSecond = 0;
        *kind = 2;
        return w;
    }
    if (g_raChain && (w = next_guess()) != 0) {
        *kind = 3;
        return w;
    }
    g_raChain = FALSE;
    return 0;
}

static void *rom_reader(void *arg)
{
    (void)arg;
    mutex_lock(&g_raLock);
    for (;;) {
        u32 blk, victim, w;
        int kind = 0;
        while (g_raStop || (w = ra_pick(&kind)) == 0) cond_wait(&g_raCond, &g_raLock);
        blk = w - 1;
        if (rom_find(blk) >= 0) continue;
        if (kind == 3) boot_rom_guess++;
        victim = rom_victim();
        g_romTag[victim] = 0;
        g_romUse[victim] = 0xFFFFFFFFu; /* protects it from rom_victim while it is being filled */
        g_raBusy = blk + 1;
        mutex_unlock(&g_raLock);
        rom_load(g_romCache + victim * ROM_BLOCK, blk);
        mutex_lock(&g_raLock);
        g_romTag[victim] = blk + 1;
        g_romUse[victim] = ++g_romClock;
        g_romPin[victim] = kind == 1 ? Platform_TicksNs() : 0;
        g_raBusy = 0;
        boot_rom_ahead++;
        /* A block the game had to wait for is usually the first of a file. Its predecessor
         * is not in the cache, so rom_ahead would not read the second one in time either.
         * Read it now. */
        if (kind == 0 && rom_find(blk + 1) < 0 && ((blk + 2) << RT_ROM_BLOCK_SHIFT) < g_romSize && g_raAhead2)
            g_raSecond = blk + 2;
        cond_broadcast(&g_raCond);
    }
    return NULL;
}

/* With the lock held: queues a stream's block b unless it is cached, being read or already
 * queued. */
static void ra_stream_want(u32 b)
{
    int k;
    if ((b << RT_ROM_BLOCK_SHIFT) >= g_romSize || rom_find(b) >= 0 || g_raBusy == b + 1) return;
    for (k = 0; k < RA_STREAM; k++) {
        if (g_raStream[k] == b + 1) return;
        if (!g_raStream[k]) {
            g_raStream[k] = b + 1;
            return;
        }
    }
    for (k = 0; k + 1 < RA_STREAM; k++) g_raStream[k] = g_raStream[k + 1]; /* full: drop the oldest */
    g_raStream[RA_STREAM - 1] = b + 1;
}

/* With the lock held: blk has just been reached. A stream (rom_in_run, in practice the
 * music) gets two blocks read ahead, so that one may be delayed by a load's reads. A file
 * being read through gets the next one. */
static void rom_ahead(u32 blk)
{
    int i = rom_find(blk);
    if (i >= 0) g_romPin[i] = 0; /* reached: unpin */
    if (!g_raOn || !blk) return;
    if (rom_in_run(blk)) {
        ra_stream_want(blk + 1);
        ra_stream_want(blk + 2);
    } else if (rom_find(blk - 1) >= 0 && rom_find(blk + 1) < 0 && g_raBusy != blk + 2 &&
               ((blk + 1) << RT_ROM_BLOCK_SHIFT) < g_romSize) {
        g_raSecond = blk + 2;
    } else {
        return;
    }
    cond_broadcast(&g_raCond);
}

/* Guessing the next file. The files of a load are spread over the image. A jump is a block that
 * does not continue one of the last few runs (the music is usually one of those). For each jump,
 * g_next has the two jumps that came after it, from traces (rom_next.h, tools/dc_romnext.py) and
 * from this session. When idle, the reader follows them two deep. */
#include "rom_next.h"
#define NEXT_NONE 0xFFFFu
#define NEXT_BLOCKS 4096
#define NEXT_RUNS 4
static u16 g_next[NEXT_BLOCKS][2];
static u32 g_runAt[NEXT_RUNS], g_runClock[NEXT_RUNS];
/* When (hw_now) each run reached its block, and whether it took longer than RUN_SLOW to get
 * there. A slow run is a stream played as it is read, like the music at about a block a
 * second, and not a file being loaded. */
static u64 g_runNow[NEXT_RUNS];
static BOOL g_runSlow[NEXT_RUNS];
#define RUN_SLOW (HW_CLOCK_HZ / 2)
/* A stream that is still playing keeps its slot among the runs for this long. A load can
 * jump between more files than there are slots, and a stream that lost its slot would look
 * like a new file and not be read ahead. */
#define RUN_KEEP (2ull * HW_CLOCK_HZ)
static BOOL run_kept(u32 i, u64 now) { return g_runSlow[i] && now - g_runNow[i] < RUN_KEEP; }
static u32 g_touchLast = 0xFFFFFFFFu, g_touchClock;
static u32 g_jump = 0xFFFFFFFFu; /* the block of the last jump */
static BOOL g_raNextOn = TRUE;    /* RH_NEXT=0: off */

static void next_init(void)
{
    u32 i;
    memset(g_next, 0xFF, sizeof g_next);
    for (i = 0; i < sizeof kRomNext / sizeof kRomNext[0]; i++) {
        if (kRomNext[i][0] >= NEXT_BLOCKS) continue;
        g_next[kRomNext[i][0]][0] = kRomNext[i][1];
        g_next[kRomNext[i][0]][1] = kRomNext[i][2];
    }
    for (i = 0; i < NEXT_RUNS; i++) g_runAt[i] = 0xFFFFFFFFu;
}

/* With the lock held: the game is at blk. */
static void next_touch(u32 blk)
{
    u32 i, old = 0;
    u64 at;
    if (blk == g_touchLast) return;
    g_touchLast = blk;
    g_touchClock++;
    at = hw_now();
    for (i = 0; i < NEXT_RUNS; i++) {
        if (g_runAt[i] == blk || g_runAt[i] + 1 == blk) {
            if (g_runAt[i] + 1 == blk) {
                u64 now = hw_now();
                g_runSlow[i] = now - g_runNow[i] > RUN_SLOW;
                g_runNow[i] = now;
            }
            g_runAt[i] = blk;
            g_runClock[i] = g_touchClock;
            return;
        }
        /* the slot touched longest ago, a playing stream only as a last resort */
        if (run_kept(old, at) != run_kept(i, at) ? run_kept(old, at) : g_runClock[i] < g_runClock[old]) old = i;
    }
    g_runAt[old] = blk;
    g_runClock[old] = g_touchClock;
    g_runNow[old] = hw_now();
    g_runSlow[old] = FALSE;
    if (g_jump < NEXT_BLOCKS && blk < NEXT_BLOCKS && g_next[g_jump][0] != blk) {
        g_next[g_jump][1] = g_next[g_jump][0];
        g_next[g_jump][0] = (u16)blk;
    }
    g_jump = blk;
    if (g_raNextOn) {
        g_raChain = TRUE;
        cond_broadcast(&g_raCond);
    }
}

/* With the lock held: the first block after the last jump's usual followers that is not in
 * the cache, as block + 1, or 0. */
static u32 next_guess(void)
{
    u32 a, b, k, c[8], n = 0;
    if (g_jump >= NEXT_BLOCKS) return 0;
    for (a = 0; a < 2; a++) {
        u32 x = g_next[g_jump][a];
        if (x == NEXT_NONE) continue;
        c[n++] = x;
        c[n++] = x + 1;
        if (a == 0) {
            b = g_next[x][0];
            if (b != NEXT_NONE) {
                c[n++] = b;
                c[n++] = b + 1;
            }
        }
    }
    for (k = 0; k < n; k++)
        if ((c[k] << RT_ROM_BLOCK_SHIFT) < g_romSize && rom_find(c[k]) < 0) return c[k] + 1;
    return 0;
}
#define RA_LOCK() mutex_lock(&g_raLock)
#define RA_UNLOCK() mutex_unlock(&g_raLock)

/* TRUE if the block that holds image offset `off` is in the cache. If not, the reader is
 * asked for it and the caller comes back later. io.c (card_start) reports this to the game
 * as a busy card, so the wait takes the DS's time instead of stalling a frame. */
u32 boot_rom_waits; /* blocks waited for this way; the readout adds them to the misses */
BOOL boot_rom_ready(u32 off)
{
    u32 blk = off >> RT_ROM_BLOCK_SHIFT;
    BOOL ok;
    if (!g_raOn || (g_romTag[g_romLast] == blk + 1 && g_touchLast == blk)) return TRUE;
    mutex_lock(&g_raLock);
    next_touch(blk);
    ok = rom_find(blk) >= 0;
    if (!ok && g_raBusy != blk + 1 && g_raWant != blk + 1) {
        g_raWant = blk + 1;
        cond_broadcast(&g_raCond);
    }
    mutex_unlock(&g_raLock);
    return ok;
}
/* TRUE if all of [off, off + len) is in the cache. If not, asks the reader for the first missing
 * block. For port/tv/system.c (TV_PORT_DISC). Only the first block counts as reached. */
BOOL boot_rom_range_ready(u32 off, u32 len)
{
    u32 b, last = (off + len - 1) >> RT_ROM_BLOCK_SHIFT;
    BOOL ok = TRUE;
    if (!boot_rom_ready(off)) return FALSE;
    if (!g_raOn) return TRUE;
    if (((u64)last << RT_ROM_BLOCK_SHIFT) >= g_romSize) last = (g_romSize - 1) >> RT_ROM_BLOCK_SHIFT;
    mutex_lock(&g_raLock);
    for (b = (off >> RT_ROM_BLOCK_SHIFT) + 1; b <= last; b++) {
        if (rom_find(b) >= 0) continue;
        ok = FALSE;
        if (g_raBusy != b + 1 && g_raWant != b + 1) {
            g_raWant = b + 1;
            cond_broadcast(&g_raCond);
        }
        break;
    }
    mutex_unlock(&g_raLock);
    return ok;
}


/* With the lock held: TRUE if a stream is at blk. */
static BOOL rom_in_run(u32 blk)
{
    u32 i;
    for (i = 0; i < NEXT_RUNS; i++)
        if (g_runAt[i] == blk && g_runSlow[i]) return TRUE;
    return FALSE;
}

/* Stops the reader and waits for its current read to finish. Needed before returning to the
 * Dreamcast's menu (dc_main.c): the BIOS takes over the drive as it is and hangs if a read
 * is still in progress. */
void boot_rom_stop(void)
{
    if (!g_raOn) return;
    mutex_lock(&g_raLock);
    g_raStop = TRUE;
    g_raOn = FALSE;
    g_raWant = 0;
    g_raSecond = 0;
    memset(g_raStream, 0, sizeof g_raStream);
    g_raChain = FALSE;
    while (g_raBusy) cond_wait(&g_raCond, &g_raLock);
    mutex_unlock(&g_raLock);
}
#else
#define rom_ahead(blk) ((void)0)
#define RA_LOCK() ((void)0)
#define RA_UNLOCK() ((void)0)
#endif

static const u8 *rom_block(u32 blk)
{
    int i;
    u32 victim;
    u8 *p;
    u64 t0;
    if (g_romTag[g_romLast] == blk + 1) return g_romCache + g_romLast * ROM_BLOCK;
    RA_LOCK();
    for (;;) {
        i = rom_find(blk);
        if (i >= 0) {
            g_romUse[i] = ++g_romClock;
            g_romLast = (u32)i;
            rom_ahead(blk);
            RA_UNLOCK();
            return g_romCache + (u32)i * ROM_BLOCK;
        }
#ifdef _arch_dreamcast
        if (g_raBusy) { /* the drive is busy, perhaps with this very block */
            t0 = Platform_TicksNs();
            cond_wait(&g_raCond, &g_raLock);
            t0 = Platform_TicksNs() - t0;
            boot_rom_ns += t0;
            if (t0 > boot_rom_max_ns) boot_rom_max_ns = t0;
            continue;
        }
#endif
        break;
    }
    victim = rom_victim();
    p = g_romCache + victim * ROM_BLOCK;
    g_romTag[victim] = 0;
    t0 = Platform_TicksNs();
    rom_load(p, blk);
    t0 = Platform_TicksNs() - t0;
    boot_rom_ns += t0;
    if (t0 > boot_rom_max_ns) boot_rom_max_ns = t0;
    g_romTag[victim] = blk + 1;
    g_romUse[victim] = ++g_romClock;
    g_romLast = victim;
    boot_rom_misses++;
    rom_ahead(blk);
    RA_UNLOCK();
    return p;
}

BOOL boot_load_rom(const char *path)
{
    u8 h[0x10];
    long size;
    g_romFile = fopen(path, "rb");
    if (!g_romFile) return FALSE;
    /* Unbuffered, so that a block is one read at a sector boundary, which the CD driver
     * does in a single command. Through stdio's buffer it would be read sector by sector. */
    setvbuf(g_romFile, NULL, _IONBF, 0);
    fseek(g_romFile, 0, SEEK_END);
    size = ftell(g_romFile);
    if (size < 0x8000) return FALSE;
    g_romSize = (u32)size;
    /* 32-byte aligned: KallistiOS reads whole sectors into such a buffer by DMA, but goes
     * sector by sector through its own cache otherwise. malloc only aligns to 8 bytes
     * there. */
#ifdef _arch_dreamcast
    g_romCache = (u8 *)memalign(32, RT_ROM_BLOCKS * ROM_BLOCK);
#else
    g_romCache = (u8 *)malloc(RT_ROM_BLOCKS * ROM_BLOCK);
#endif
    if (!g_romCache) return FALSE;
    memset(g_romTag, 0, sizeof g_romTag);
    io_card_set_rom(NULL, g_romSize);
    boot_rom_read(h, 0, sizeof h);
    if (memcmp(h + 0x0C, "BRJE", 4) != 0) return FALSE;
#ifdef PORT_XBOX_BUTTONS
    xbox_buttons_build();
    memset(g_romTag, 0, sizeof g_romTag); /* blocks cached while building do not have the changes */
#endif
#ifdef _arch_dreamcast
    if (getenv("RH_AHEAD2")) g_raAhead2 = atoi(getenv("RH_AHEAD2")) != 0;
    if (getenv("RH_NEXT")) g_raNextOn = atoi(getenv("RH_NEXT")) != 0;
    if (getenv("RH_SEEK")) g_seekMs = (u32)atoi(getenv("RH_SEEK"));
    next_init();
    g_raOn = getenv("RH_NO_READAHEAD") == NULL && thd_create(true, rom_reader, NULL) != NULL;
#endif
    return TRUE;
}

void boot_rom_read(void *dst, u32 off, u32 len)
{
    u8 *d = (u8 *)dst;
    while (len) {
        u32 in = off & (ROM_BLOCK - 1), n = ROM_BLOCK - in;
        if (n > len) n = len;
        memcpy(d, rom_block(off >> RT_ROM_BLOCK_SHIFT) + in, n);
        d += n;
        off += n;
        len -= n;
    }
}
#endif

static void w32(u32 a, u32 v) { memcpy(hw_main_ram + (a & 0x3FFFFF), &v, 4); }
static void w16(u32 a, u16 v) { memcpy(hw_main_ram + (a & 0x3FFFFF), &v, 2); }

static void cpu_reset(Cpu *c, int id, u32 entry, u32 spSys, u32 spIrq, u32 spSvc)
{
    memset(c, 0, sizeof *c);
    c->id = id;
    c->cpsr = MODE_SYS | 0xC0;
    c->bank13[0] = spSys;
    c->bank13[2] = spIrq;
    c->bank13[3] = spSvc;
    c->r[13] = spSys;
    c->r[12] = entry;
    c->r[14] = entry;
    c->r[15] = entry;
}

void boot_direct(void)
{
    static u8 h[0x170];
    u32 a9rom, a9entry, a9ram, a9size, a7rom, a7entry, a7ram, a7size;
    u32 chip = io_card_chip_id();
    u8 user[0x70];
    u32 i;
    boot_rom_read(h, 0, sizeof h);
    a9rom = rd32le(h + 0x20), a9entry = rd32le(h + 0x24), a9ram = rd32le(h + 0x28), a9size = rd32le(h + 0x2C);
    a7rom = rd32le(h + 0x30), a7entry = rd32le(h + 0x34), a7ram = rd32le(h + 0x38), a7size = rd32le(h + 0x3C);

    bus_reset();
    io_reset();
    vram_reset();
    gpu2d_reset();
    gpu3d_reset();
    sound_reset();
    spi_reset();
    rtc_reset();

    /* the program images */
    for (i = 0; i < a9size; i++) {
        u32 a = a9ram + i;
        u8 b;
        boot_rom_read(&b, a9rom + i, 1);
        if ((a >> 24) == 2) hw_main_ram[a & 0x3FFFFF] = b;
    }
    for (i = 0; i < a7size; i++) {
        u32 a = a7ram + i;
        u8 b;
        boot_rom_read(&b, a7rom + i, 1);
        if ((a >> 24) == 2) hw_main_ram[a & 0x3FFFFF] = b;
        else if (a >= 0x03800000) rt_arm7_wram[a & 0xFFFF] = b;
    }

    /* the header copy and the boot information */
    memcpy(hw_main_ram + (0x027FFE00 & 0x3FFFFF), h, 0x170);
    w32(0x027FF800, chip);
    w32(0x027FF804, chip);
    w16(0x027FF808, (u16)(h[0x15E] | (h[0x15F] << 8)));
    w16(0x027FF80A, (u16)(h[0x6C] | (h[0x6D] << 8)));
    w16(0x027FF850, 0x5835);
    w32(0x027FFC00, chip);
    w32(0x027FFC04, chip);
    w16(0x027FFC08, (u16)(h[0x15E] | (h[0x15F] << 8)));
    w16(0x027FFC0A, (u16)(h[0x6C] | (h[0x6D] << 8)));
    w16(0x027FFC10, 0x5835);
    w16(0x027FFC30, 0xFFFF);
    w16(0x027FFC40, 0x0001); /* booted from a card */
    spi_firmware_user_settings(user);
    memcpy(hw_main_ram + (0x027FFC80 & 0x3FFFFF), user, sizeof user);

    cpu_reset(&rt_cpu9, HW_ARM9, a9entry, 0x03002F7C, 0x03003F80, 0x03003FC0);
    cpu_reset(&rt_cpu7, HW_ARM7, a7entry, 0x0380FD80, 0x0380FF80, 0x0380FFC0);
    rt_dtcm_base = 0x027E0000;
    RT_DTCM_MOVED();

    /* registers the firmware leaves set */
    vram_write32(0x04000244, 0x03u << 24, 0xFF000000u); /* WRAMCNT: all shared WRAM to the ARM7 */
    io_write16(HW_ARM9, 0x04000304, 0x0203);            /* POWCNT1: LCDs and 2D engines on */
    io_write16(HW_ARM7, 0x04000304, 0x0001);            /* POWCNT2: speaker on */
}
