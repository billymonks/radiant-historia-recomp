/*
 * Features that work in every layout: music during loads and disc reads, the analog stick in the
 * field, and the reset chord's way back to the title.
 *
 * Some of these have to wait. Never wait inside a host frame, or no save state could be taken.
 * Instead the game is made to call the waiting function with the patch's own address as the return
 * address, and the patch runs again after it. Anything kept between those calls goes in the game's
 * registers or on its stack.
 */
#include "tv_parts.h"

/* ---- the game's functions and data, by address ---- */
#define SYSTEM_HALT 0x02000568u      /* SVC_Halt: sleeps until the next interrupt */
#define SYSTEM_ATAN2 0x02002404u     /* FX_Atan2Idx */
#define SYSTEM_SLEEP 0x020066E0u     /* OS_Sleep (msec) */
#define SYSTEM_GET_TICK 0x02007904u  /* OS_GetTick */
#define SYSTEM_SERVER 0x021256B4u    /* serves the music */
#define SYSTEM_TO_CHECK 0x02139FC4u  /* the backup check (main loop state 39), then the title */

#define SYSTEM_SOUND 0x021624F8u     /* -> the sound state; the server's last tick at +4 */
#define SYSTEM_LAST_TICK 0x021624FCu
#define SYSTEM_DATA_FILE 0x021625C8u /* the FSFile of Data.bin */
#define SYSTEM_SNDARC 0x0216CAD0u    /* -> the sound archive; its FSFile at +0x34 */
#define SYSTEM_THREAD 0x0215CDECu    /* -> -> the current thread; its id at +0x6C */
#define SYSTEM_ALARMS 0x0215D138u    /* nonzero once the alarms are set up */
#define SYSTEM_SCHED_OFF 0x0215CDE8u /* the scheduler's disable count */
#define SYSTEM_CARD_STATE 0x0215F760u /* the card's read function at +0xC */
#define SYSTEM_REG_IME 0x04000208u
#define SYSTEM_REG_IE 0x04000210u

#define SYSTEM_FSFILE_POS 0x2C  /* image offset of the next byte to read */
#define SYSTEM_PIECE 0x800

/* OS_GetTick counts 64 cycles of the 33.514 MHz clock, 8,728 to a frame. The music is
 * served at most every eighth of a frame. */
#define SYSTEM_SERVE_TICKS 1091u

/* ---- waits ---- */

/* Makes the game call fn and return to back, the patch's own address, so the patch is asked
 * again. */
static u32 system_guest_call(Cpu *c, u32 fn, u32 back)
{
    c->r[14] = back;
    return fn;
}

/* TRUE if the card has the image's bytes [addr, addr + len) ready. If not, the drive is
 * asked for the first missing one. Always TRUE on the PC. */
static BOOL system_disc_has(u32 addr, s32 len)
{
    Tv_Port(TV_PORT_DISC_LEN, (u32)len);
    Tv_Port(TV_PORT_DISC, addr);
    return Tv_PortRead(TV_PORT_DISC) != 0;
}

/* A wait only ends if interrupts are taken. The game's first reads at boot run with them
 * off. */
static BOOL system_irqs_taken(Cpu *c)
{
    return (GR16(SYSTEM_REG_IME) & 1) != 0 && (c->cpsr & 0x80) == 0;
}

static BOOL system_can_halt(Cpu *c)
{
    return (GR32(SYSTEM_REG_IE) & 1) != 0 && system_irqs_taken(c);
}

static BOOL system_can_sleep(Cpu *c)
{
    return GR16(SYSTEM_ALARMS) != 0 && GR32(SYSTEM_SCHED_OFF) == 0 && system_irqs_taken(c);
}

static BOOL system_main_thread(void)
{
    return GR32(GR32(GR32(SYSTEM_THREAD)) + 0x6C) == 0;
}

/* TRUE when the music is due to be served. The tick is then recorded, and the caller has
 * the game run the server. */
static BOOL system_serve_due(Cpu *c)
{
    u32 st = GR32(SYSTEM_SOUND);
    u64 now, last;
    if (!system_main_thread() || st == 0) return FALSE;
    if (!(GR8(st + 0x18) & 1) && !(GR8(st + 0x19) & 1)) return FALSE;
    now = tv_callv64(c, SYSTEM_GET_TICK, 0, NULL);
    last = (u64)GR32(SYSTEM_LAST_TICK) | (u64)GR32(SYSTEM_LAST_TICK + 4) << 32;
    if (now - last < SYSTEM_SERVE_TICKS) return FALSE;
    GW32(SYSTEM_LAST_TICK, (u32)now);
    GW32(SYSTEM_LAST_TICK + 4, (u32)(now >> 32));
    return TRUE;
}

/* Before a main thread read that would block on the drive, halts until the next interrupt
 * and serves the music meanwhile. Returns 0 once the read can be made. Only the Dreamcast
 * ever waits. */
static u32 system_disc_wait(Cpu *c, u32 pos, s32 len, u32 back)
{
    if (system_disc_has(pos, len) || !system_can_halt(c)) return 0;
    if (system_serve_due(c)) return system_guest_call(c, SYSTEM_SERVER, back);
    return system_guest_call(c, SYSTEM_HALT, back);
}

/* ---- the music's server during a load (tv layout) ---- The heap functions run the server on
 * every call during a load, hundreds of times a frame, mostly for nothing. This hook in
 * 0x021091B4, after it takes its tick, limits it to once every eighth of a frame. */
static u32 system_serve_throttle(Cpu *c)
{
    u64 now = (u64)c->r[0] | (u64)c->r[1] << 32;
    u64 last = (u64)GR32(SYSTEM_LAST_TICK) | (u64)GR32(SYSTEM_LAST_TICK + 4) << 32;
    return now - last < SYSTEM_SERVE_TICKS ? 0x02109200u : 0;
}

/* ---- waiting for a load's textures at the end of the frame (Dreamcast) ---- The backend
 * converts them over several frames and keeps the last picture up (TV_PORT_TEX_WAIT). The main
 * loop waits here at the end of 0x02109040, still serving the music. r4 is about to be restored
 * from the stack at both returns, so it can count the halts. The limit of 240 is a backstop. */
#define SYSTEM_TEX_WAIT_MAX 240u
#define SYSTEM_UPDATE_RET 0x021090ECu

static u32 system_tex_wait(Cpu *c)
{
    if (c->r[4] - 1 >= SYSTEM_TEX_WAIT_MAX || (Tv_PortRead(TV_PORT_TEX_WAIT) & 0xFF) == 0 ||
        !system_main_thread() || !system_can_halt(c))
        return 0;
    if (system_serve_due(c)) return system_guest_call(c, SYSTEM_SERVER, SYSTEM_UPDATE_RET);
    c->r[4]++;
    return system_guest_call(c, SYSTEM_HALT, SYSTEM_UPDATE_RET);
}

/* The return taken when no music plays; r0 holds the second channel's flags. */
static u32 system_update_idle(Cpu *c)
{
    return (c->r[0] & 1) ? 0 : system_tex_wait(c);
}

/* ---- reads that wait for the drive (the Dreamcast) ---- */

/* A piece of Data.bin is read once the disc has it. Hooked at the read in 0x0210A3D8: r6 is
 * the length, r10 the destination. */
static u32 system_data_read(Cpu *c)
{
    u32 np = system_disc_wait(c, GR32(SYSTEM_DATA_FILE + SYSTEM_FSFILE_POS), (s32)c->r[6], 0x0210A474u);
    if (np) return np;
    c->r[0] = SYSTEM_DATA_FILE;
    c->r[1] = c->r[10];
    c->r[2] = c->r[6];
    return 0;
}

/* A read of the sound archive, for a sound effect about to play, is made once the disc has
 * it. Hooked in 0x0200BB3C before its command: r5 is the file, the length is at sp + 4. */
static u32 system_sndarc_read(Cpu *c)
{
    u32 arc = GR32(SYSTEM_SNDARC);
    s32 len = (s32)GR32(c->r[13] + 4);
    if (arc != 0 && c->r[5] == arc + 0x34 && len > 0) {
        u32 np = system_disc_wait(c, GR32(c->r[5] + SYSTEM_FSFILE_POS), len < SYSTEM_PIECE ? len : SYSTEM_PIECE,
                                  0x0200BB5Cu);
        if (np) return np;
    }
    c->r[0] = c->r[5];
    return 0;
}

/* Every card read goes through the card thread's task (0x02010BF4). Hooked at its call of the
 * read function: r1 destination, r2 image offset, r3 length.
 *
 * What the disc does not have yet is read in pieces as it arrives, while the card thread sleeps.
 * Meanwhile r4 is 1 (normally 0) and the remaining destination, offset and length are on the
 * stack. */
#define SYSTEM_CARD_CALL 0x02010C14u
#define SYSTEM_CARD_DONE 0x02010C18u
#define SYSTEM_SLEEP_MS 2

static u32 system_card_read(Cpu *c)
{
    u32 sp, dst, src, len, n;
    if (c->r[4] == 0) {
        if (c->r[3] == 0 || system_disc_has(c->r[2], (s32)c->r[3]) || !system_can_sleep(c)) return 0;
        c->r[13] -= 16;
        GW32(c->r[13], c->r[1]);
        GW32(c->r[13] + 4, c->r[2]);
        GW32(c->r[13] + 8, c->r[3]);
        c->r[4] = 1;
    }
    sp = c->r[13];
    dst = GR32(sp);
    src = GR32(sp + 4);
    len = GR32(sp + 8);
    if (len == 0) {
        c->r[13] = sp + 16;
        c->r[4] = 0;
        return SYSTEM_CARD_DONE;
    }
    n = len;
    if (!system_disc_has(src, (s32)len) && system_can_sleep(c)) {
        n = SYSTEM_PIECE - (src & (SYSTEM_PIECE - 1));
        if (n > len) n = len;
        if (!system_disc_has(src, (s32)n) && system_can_sleep(c)) {
            c->r[0] = SYSTEM_SLEEP_MS;
            return system_guest_call(c, SYSTEM_SLEEP, SYSTEM_CARD_CALL);
        }
    }
    GW32(sp, dst + n);
    GW32(sp + 4, src + n);
    GW32(sp + 8, len - n);
    c->r[0] = 0;
    c->r[1] = dst;
    c->r[2] = src;
    c->r[3] = n;
    return system_guest_call(c, GR32(SYSTEM_CARD_STATE + 0xC), SYSTEM_CARD_CALL);
}

/* ---- the field's player and the analog stick ---- The player moves at the stick's exact angle,
 * and walks when it is only pushed part of the way. B still walks too.
 *
 * The game reads the camera's yaw when the direction changes. The stick reports the nearest
 * d-pad direction, so the yaw is read again when it crosses into the next one. With the stick at
 * rest the game's code runs unchanged. */
#define SYSTEM_STICK_DEAD 32
#define SYSTEM_STICK_RUN 110

static s32 system_stick(s32 *x, s32 *y)
{
    u32 v = Tv_PortRead(TV_PORT_STICK);
    *x = (s16)(v & 0xFFFF);
    *y = (s16)(v >> 16);
    return *x * *x + *y * *y;
}

static BOOL system_stick_walks(void)
{
    s32 x, y, m = system_stick(&x, &y);
    return m > SYSTEM_STICK_DEAD * SYSTEM_STICK_DEAD && m < SYSTEM_STICK_RUN * SYSTEM_STICK_RUN;
}

/* 0x020781B0's direction bits (up 0x10, down 4, left 2, right 8) by eighth of the circle,
 * with 0 to the right. */
static const u8 system_octant_dir[8] = {0x08, 0x0c, 0x04, 0x06, 0x02, 0x12, 0x10, 0x18};

/* Hooked in 0x020781B0 after it has set the d-pad's direction (r12) and the walk flag.
 * Replaces them with the stick's and continues at the movement code with the angle in r3. */
static u32 system_stick_move(Cpu *c)
{
    s32 x, y, m = system_stick(&x, &y);
    u32 angle, obj = c->r[0];
    if (m <= SYSTEM_STICK_DEAD * SYSTEM_STICK_DEAD) return 0;
    angle = tv_call(c, SYSTEM_ATAN2, (u32)y, (u32)x) & 0xFFFF;
    if (m < SYSTEM_STICK_RUN * SYSTEM_STICK_RUN) GW32(obj + 0xAC, GR32(obj + 0xAC) | 0x10);
    c->r[12] = system_octant_dir[((angle + 0x1000) >> 13) & 7];
    c->r[3] = angle;
    return 0x020782D8u;
}

/* The field's walking mode (0x02042118) walks while B is held, or the stick is pushed part
 * way. */
static u32 system_stick_walk(Cpu *c)
{
    (void)c;
    return system_stick_walks() ? 0x0204236Cu : 0;
}

/* ---- back to the title ---- After the reset chord (port/rt/main.c) the main loop starts with
 * the logos (0x020A80DC). With TV_PORT_TO_TITLE set, the backup check runs instead and returns
 * the title's state, as after a game over. */
static u32 system_logos(Cpu *c)
{
    (void)c;
    if (Tv_PortRead(TV_PORT_TO_TITLE) == 0) return 0;
    Tv_Port(TV_PORT_TO_TITLE, 0);
    return SYSTEM_TO_CHECK;
}

/* ---- tables ---- */

const TvHook tv_hooks_system[] = {
    {0x020A80DC, system_logos, 1},
    TV_HOOKS_END,
};

const TvHook tv_patches_system[] = {
    {0x0200BB5C, system_sndarc_read, 1},
    {0x02010C14, system_card_read, 1},
    {0x02042354, system_stick_walk, 1},
    {0x02078208, system_stick_move, 1},
    {0x021090D8, system_update_idle, 1},
    {0x021090EC, system_tex_wait, 1},
    {0x021091F4, system_serve_throttle, 0},
    {0x0210A474, system_data_read, 1},
    TV_HOOKS_END,
};

void tv_reset_system(void) {}
