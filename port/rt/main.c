/*
 * Runs the game: command line, frame loop, input scripts, save states and autosaves. The Dreamcast
 * calls main as rh_main.
 *
 *   rh_pc [--rom baserom.nds] [--save rh.sav] [--save-type N] [port options]
 *         [--load-state FILE] [--save-state-at FRAME FILE] [--state-file FILE] [--states-dir DIR]
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "port/platform.h"
#include "port/port.h"
#include "rt_internal.h"
#ifdef RH_HW_RENDERER
#include "gl_gpu.h" /* rh_pc's hardware renderer (port/sdl2) */
#include "../tv/tv_screens.h"
#endif
#ifdef RH_FRONTEND
#include "frontend.h"
#endif

/* Input script (--script). Each line is "FIRST LAST keys...", with keys a b x y l r start select
 * up down left right or "touch X Y", and holds those inputs in frames FIRST to LAST. */
typedef struct ScriptLine {
    long first, last;
    u16 keys;
    BOOL touch;
    int tx, ty;
} ScriptLine;
#ifdef _MSC_VER
#define rt_strtok strtok_s
#else
#define rt_strtok strtok_r
#endif
#define RT_DELIM " \t\r\n"
static ScriptLine *g_script;
static int g_scriptCap;
static int g_scriptCount;

static void load_script(const char *path)
{
    static const struct { const char *name; u16 bit; } names[] = {
        {"a", PORT_KEY_A}, {"b", PORT_KEY_B}, {"x", PORT_KEY_X}, {"y", PORT_KEY_Y}, {"l", PORT_KEY_L},
        {"r", PORT_KEY_R}, {"start", PORT_KEY_START}, {"select", PORT_KEY_SELECT}, {"up", PORT_KEY_UP},
        {"down", PORT_KEY_DOWN}, {"left", PORT_KEY_LEFT}, {"right", PORT_KEY_RIGHT}};
    char line[256];
    FILE *f = fopen(path, "r");
    if (!f) { fprintf(stderr, "cannot open script %s\n", path); return; }
    while (fgets(line, sizeof line, f)) {
        ScriptLine *L;
        if (g_scriptCount == g_scriptCap) {
            g_scriptCap = g_scriptCap ? g_scriptCap * 2 : 1024;
            g_script = (ScriptLine *)realloc(g_script, sizeof(ScriptLine) * (size_t)g_scriptCap);
        }
        L = &g_script[g_scriptCount];
        char *tok, *ctx = NULL;
        memset(L, 0, sizeof *L);
        tok = rt_strtok(line, RT_DELIM, &ctx);
        if (!tok || tok[0] == '#') continue;
        L->first = atol(tok);
        tok = rt_strtok(NULL, RT_DELIM, &ctx);
        if (!tok) continue;
        L->last = atol(tok);
        while ((tok = rt_strtok(NULL, RT_DELIM, &ctx)) != NULL) {
            size_t i;
            if (strcmp(tok, "touch") == 0) {
                char *xs = rt_strtok(NULL, RT_DELIM, &ctx), *ys = rt_strtok(NULL, RT_DELIM, &ctx);
                L->touch = TRUE;
                L->tx = xs ? atoi(xs) : 128;
                L->ty = ys ? atoi(ys) : 96;
                continue;
            }
            for (i = 0; i < sizeof names / sizeof names[0]; i++)
                if (strcmp(tok, names[i].name) == 0) L->keys |= names[i].bit;
        }
        g_scriptCount++;
    }
    fclose(f);
}

/* Bot for unattended testing (--bot SEED). Walks until the screen stops changing, then turns,
 * and presses A now and then. Logs each new location and takes a screenshot of it. */
static struct {
    BOOL on;
    u32 rng;
    u16 dir;
    int holdLeft, stuckFrames;
    u32 lastSig, seen[512];
    int nseen;
} g_bot;

static long g_botUntil; /* --bot-until FRAME: only the script plays from this frame on */
static long g_botFrom = 4000; /* --bot-from FRAME: only the script plays before this frame */
static BOOL g_botExplore; /* --bot-explore: steer by the player's position instead of at random */
static const char *g_botShotPrefix; /* --shot PREFIX: also save a screenshot of each new screen */

static u32 bot_rand(void)
{
    g_bot.rng = g_bot.rng * 1103515245u + 12345u;
    return g_bot.rng >> 8;
}

static u32 region_hash(const u16 *fb, int x0, int y0, int w, int h)
{
    u32 hsh = 2166136261u;
    int x, y;
    for (y = y0; y < y0 + h; y++)
        for (x = x0; x < x0 + w; x++) hsh = (hsh ^ fb[y * 256 + x]) * 16777619u;
    return hsh;
}

static u32 ram32(u32 a) { u32 v; memcpy(&v, hw_main_ram + (a & 0x3FFFFC), 4); return v; }
static u16 ram16(u32 a) { u16 v; memcpy(&v, hw_main_ram + (a & 0x3FFFFE), 2); return v; }

/*
 * The bot in battles. Returns FALSE if there is none (menu object, pointer at 0x02160A74). In the
 * command menu (state +0x9C == 2) it moves the cursor (+0xBC) to Attack, or the first command the
 * mask allows (+0x1B0; tutorials may allow only one), and presses A. In skill lists and target
 * selection it presses A and sometimes a direction. Never B.
 */
static BOOL bot_battle(long frame)
{
    static const u16 dirs[4] = {PORT_KEY_UP, PORT_KEY_DOWN, PORT_KEY_LEFT, PORT_KEY_RIGHT};
    static unsigned tick;
    u32 menu = ram32(0x02160A74);
    u16 mask, cursor;
    int want = 0;
    if ((menu >> 24) != 0x02) return FALSE;
    if (frame % 24 >= 3) return TRUE;
    mask = ram16(menu + 0x1B0);
    cursor = ram16(menu + 0xBC);
    if (ram16(menu + 0x9C) == 2 && mask) {
        if (!(mask & 1)) while (want < 15 && !(mask & (1u << want))) want++;
        /* every other press is A: tutorial text boxes lock the cursor until they are closed */
        if (cursor != want && (++tick & 1)) {
            hw_input.keys |= cursor > want ? PORT_KEY_UP : PORT_KEY_DOWN;
            return TRUE;
        }
        hw_input.keys |= PORT_KEY_A;
        return TRUE;
    }
    if (bot_rand() % 5 == 0) hw_input.keys |= dirs[bot_rand() % 4];
    else hw_input.keys |= PORT_KEY_A;
    return TRUE;
}

/*
 * Exploring by position (--bot-explore). 0x0216009C points to the player's position (x, y, z,
 * 20.12). For each area the bot remembers visited and blocked cells of 16 units and heads for new
 * ones. It learns where each d-pad direction leads, since the camera angle differs between maps.
 * FALSE if there is no position (menus, scenes).
 */
#ifndef RT_SMALL
#define EXP_HASH 65536
#else
#define EXP_HASH 4096 /* to save RAM on the Dreamcast */
#endif
static u64 g_cellKey[EXP_HASH];
static u8 g_cellState[EXP_HASH]; /* 0x80 used, 1 visited, 2 blocked */

static u8 *cell_get(u32 map, s32 cx, s32 cz, BOOL insert)
{
    static u8 none;
    u64 k = ((u64)map << 32) | ((u64)(u16)cx << 16) | (u16)cz;
    u32 h = (u32)((k * 0x9E3779B97F4A7C15ull) >> 48), i;
    for (i = 0; i < EXP_HASH; i++) {
        u32 s = (h + i) & (EXP_HASH - 1);
        if (!(g_cellState[s] & 0x80)) {
            if (!insert) { none = 0; return &none; }
            g_cellKey[s] = k;
            g_cellState[s] = 0x80;
            return &g_cellState[s];
        }
        if (g_cellKey[s] == k) return &g_cellState[s];
    }
    none = 0;
    return &none; /* table full */
}

static struct {
    u32 map, pendingMap;
    int pendingFrames;
    s32 lastX, lastZ;
    int dir, holdLeft, still, stalls;
    s32 stallX, stallZ;
    double vx[8], vz[8];
    int vn[8];
} g_exp = {0, 0, 0, 0, 0, -1};

static BOOL bot_explore(u32 banner)
{
    static const u16 keys[8] = {PORT_KEY_UP, PORT_KEY_DOWN, PORT_KEY_LEFT, PORT_KEY_RIGHT,
                                PORT_KEY_UP | PORT_KEY_LEFT, PORT_KEY_UP | PORT_KEY_RIGHT,
                                PORT_KEY_DOWN | PORT_KEY_LEFT, PORT_KEY_DOWN | PORT_KEY_RIGHT};
    u32 pp = ram32(0x0216009C); /* the player object's position vector */
    s32 x, z;
    BOOL moved;
    int d;
    if ((pp >> 22) != (0x02000000u >> 22)) return FALSE;
    x = (s32)ram32(pp);
    z = (s32)ram32(pp + 8);
    if (!x && !z) return FALSE;
    /* the area changes once its banner has been stable for half a second */
    if (banner != g_exp.map) {
        if (banner != g_exp.pendingMap) { g_exp.pendingMap = banner; g_exp.pendingFrames = 0; }
        if (++g_exp.pendingFrames >= 30) {
            g_exp.map = banner;
            memset(g_exp.vn, 0, sizeof g_exp.vn);
            memset(g_exp.vx, 0, sizeof g_exp.vx);
            memset(g_exp.vz, 0, sizeof g_exp.vz);
            g_exp.holdLeft = 0;
        }
    }
    *cell_get(g_exp.map, x >> 16, z >> 16, TRUE) |= 1;
    moved = x != g_exp.lastX || z != g_exp.lastZ;
    if (g_exp.dir >= 0 && moved && abs(x - g_exp.lastX) < (16 << 12) && abs(z - g_exp.lastZ) < (16 << 12)) {
        g_exp.vx[g_exp.dir] += x - g_exp.lastX;
        g_exp.vz[g_exp.dir] += z - g_exp.lastZ;
        g_exp.vn[g_exp.dir]++;
    }
    g_exp.still = moved ? 0 : g_exp.still + 1;
    if (g_exp.dir >= 0 && g_exp.still > 12 && g_exp.vn[g_exp.dir] >= 3) {
        /* walked into something: mark the cell ahead as blocked */
        double l = sqrt(g_exp.vx[g_exp.dir] * g_exp.vx[g_exp.dir] + g_exp.vz[g_exp.dir] * g_exp.vz[g_exp.dir]);
        if (l > 0)
            *cell_get(g_exp.map, (s32)(x + g_exp.vx[g_exp.dir] / l * (16 << 12)) >> 16,
                      (s32)(z + g_exp.vz[g_exp.dir] / l * (16 << 12)) >> 16, TRUE) |= 2;
    }
    if (g_exp.still > 12) g_exp.stalls++;
    if (moved && (abs(x - g_exp.stallX) > (24 << 12) || abs(z - g_exp.stallZ) > (24 << 12))) {
        g_exp.stalls = 0;
        g_exp.stallX = x;
        g_exp.stallZ = z;
    }
    g_exp.lastX = x;
    g_exp.lastZ = z;
    if (g_exp.holdLeft <= 0 || g_exp.still > 12) {
        double best = -1e9;
        int bestDir = 0;
        for (d = 0; d < 8; d++) {
            double score = (double)(bot_rand() % 1000) / 2000.0;
            if (g_exp.vn[d] < 3) {
                score += 2.0; /* not learned yet in this area */
            } else {
                double l = sqrt(g_exp.vx[d] * g_exp.vx[d] + g_exp.vz[d] * g_exp.vz[d]);
                int s;
                for (s = 1; s <= 6 && l > 0; s++) {
                    u8 st = *cell_get(g_exp.map, (s32)(x + g_exp.vx[d] / l * (s * (16 << 12))) >> 16,
                                      (s32)(z + g_exp.vz[d] / l * (s * (16 << 12))) >> 16, FALSE);
                    if (st & 2) { score -= 1.0; break; }
                    score += (st & 1) ? 0.1 : 1.0;
                }
            }
            if (d == g_exp.dir && g_exp.still > 12) score -= 10.0;
            if (score > best) { best = score; bestDir = d; }
        }
        if (g_exp.stalls >= 4) { /* boxed in: wander at random for a while */
            bestDir = (int)(bot_rand() % 8);
            g_exp.stalls = 0;
            g_exp.holdLeft = 60 + (int)(bot_rand() % 60);
        }
        g_exp.dir = bestDir;
        if (g_exp.holdLeft <= 0) g_exp.holdLeft = 20 + (int)(bot_rand() % 40);
        g_exp.still = 0;
    }
    g_exp.holdLeft--;
    hw_input.keys |= keys[g_exp.dir];
    {
        static int dbg = -1, n;
        if (dbg < 0) dbg = getenv("RH_BOTLOG") != NULL;
        if (dbg && (++n % 60) == 0)
            fprintf(stderr, "explore map %08X pos %d,%d dir %d still %d learned %d %d %d %d %d %d %d %d\n", g_exp.map,
                    x >> 12, z >> 12, g_exp.dir, g_exp.still, g_exp.vn[0], g_exp.vn[1], g_exp.vn[2], g_exp.vn[3],
                    g_exp.vn[4], g_exp.vn[5], g_exp.vn[6], g_exp.vn[7]);
    }
    return TRUE;
}

static void bot_step(long frame)
{
    static const u16 dirs[4] = {PORT_KEY_UP, PORT_KEY_DOWN, PORT_KEY_LEFT, PORT_KEY_RIGHT};
    const u16 *top = gpu2d_framebuffer(0), *bottom = gpu2d_framebuffer(1);
    u32 sig, banner;
    int i;
    if (frame < g_botFrom || !top) return; /* until then the script plays */
    sig = region_hash(bottom, 0, 0, 256, 192) ^ region_hash(top, 0, 0, 256, 192);
    banner = region_hash(top, 60, 26, 140, 14);
    if (bot_battle(frame)) return;
    for (i = 0; i < g_bot.nseen && g_bot.seen[i] != banner; i++) {}
    if (i == g_bot.nseen && g_bot.nseen < 512 && (frame % 30) == 0) {
        char path[600];
        g_bot.seen[g_bot.nseen++] = banner;
        if (g_botShotPrefix) {
            snprintf(path, sizeof path, "%s_new_%06ld.bmp", g_botShotPrefix, frame);
            Platform_RequestScreenshot(path);
        }
        fprintf(stderr, "bot: new screen signature at frame %ld (%d seen)\n", frame, g_bot.nseen);
    }
    if (g_botExplore && bot_explore(banner)) {
        if ((frame % 90) < 3) hw_input.keys |= PORT_KEY_A;
        if ((frame % 90) >= 45 && (frame % 90) < 48) hw_input.keys |= PORT_KEY_B;
        return;
    }
    if (sig == g_bot.lastSig) g_bot.stuckFrames++; else g_bot.stuckFrames = 0;
    g_bot.lastSig = sig;
    if (g_bot.holdLeft <= 0 || g_bot.stuckFrames > 20) {
        g_bot.dir = dirs[bot_rand() % 4];
        g_bot.holdLeft = 30 + (int)(bot_rand() % 150);
        g_bot.stuckFrames = 0;
    }
    g_bot.holdLeft--;
    hw_input.keys |= g_bot.dir;
    /* A talks and advances text. B, half a period later, leaves menus opened by accident, such as
     * save prompts and shops. */
    if ((frame % 90) < 3) hw_input.keys |= PORT_KEY_A;
    if ((frame % 90) >= 45 && (frame % 90) < 48) hw_input.keys |= PORT_KEY_B;
}

/* --record FILE: writes the inputs of the run as a script */
static FILE *g_record;
static long g_recStart = -1;
/* Total ns of the tv frame and present, of input and audio, and of the DS frame, for the status
 * line and the Dreamcast readout. */
u64 g_hostNs[3];
static u16 g_recKeys;
static BOOL g_recPen;
static int g_recX, g_recY;

static void record_flush(long lastFrame)
{
    static const char *names[] = {"a", "b", "select", "start", "right", "left", "up", "down", "r", "l", "x", "y"};
    int i;
    if (g_recStart < 0) return;
    fprintf(g_record, "%ld %ld", g_recStart, lastFrame);
    for (i = 0; i < 12; i++)
        if (g_recKeys & (1u << i)) fprintf(g_record, " %s", names[i]);
    if (g_recPen) fprintf(g_record, " touch %d %d", g_recX, g_recY);
    fprintf(g_record, "\n");
    g_recStart = -1;
}

static void record_keys(long frame)
{
    u16 k = hw_input.keys & 0x0FFF;
    BOOL pen = hw_input.penDown;
    if (g_recStart >= 0 && (k != g_recKeys || pen != g_recPen || (pen && (hw_input.penX != g_recX || hw_input.penY != g_recY))))
        record_flush(frame - 1);
    if (g_recStart < 0 && (k || pen)) {
        g_recStart = frame;
        g_recKeys = k;
        g_recPen = pen;
        g_recX = hw_input.penX;
        g_recY = hw_input.penY;
    }
}

/* Frames for which the tv screen stays black unless the game draws a tv screen (tv_frame). Set at
 * boot and at a reset (reset_chord), because the DS screens are blank white until the logos or
 * the title. It is limited in case no tv screen comes. Loading a save state clears it. */
#define TV_BLANK_MAX 600
#define WORK_TITLE 0x0216013C /* data_0216013c: the intro and the title */
static int g_tvBlank = TV_BLANK_MAX;
/* Set from the reset chord until the game's next tv screen, or until g_tvBlank runs out, while
 * the game reloads. On the Dreamcast the governor does not hold the ARM9 then (sched.c), and a
 * card read of a block that is not in the cache loads it at once (io.c). */
int rt_reset_reload;

/* TV layout (--layout tv, docs/tv_layer.md). Frames drawn for the tv screen are shown as they
 * are. Others show the DS screens stacked, or nothing before the game's first tv screen
 * (g_tvBlank). */
static void tv_frame(void)
{
    const u16 *tv;
    if (Port_GetCompositor()->layout != COMPOSITOR_LAYOUT_TV) {
        rt_tv_on = 0;
        Port_SetTvFrame(NULL, 0, 0);
        Port_SetTvBlank(FALSE);
        return;
    }
    rt_tv_on = 1;
    tv = gpu2d_tv_frame();
    /* While the game reloads after a reset, the 3D engine still outputs its last tv frame from
     * before the reset. The next one is the title's, which has its work by then. */
    if (rt_reset_reload && !ram32(WORK_TITLE)) tv = NULL;
    if (tv) g_tvBlank = 0;
    else if (g_tvBlank) g_tvBlank--;
    if (!g_tvBlank) rt_reset_reload = 0;
    Port_SetTvBlank(g_tvBlank != 0);
    Port_SetTvFrame(tv, gpu2d_tv_width() * hw_tv_scale, HW_TV_H * hw_tv_scale);
}

/*
 * The reset chord, A+B+X+Y+Start.
 * - Before or at the title (each screen has a work pointer in bss), the program ends with
 *   RT_EXIT_SYSTEM. The Dreamcast goes to its menu.
 * - Elsewhere it holds L+R+Start+Select for RESET_HOLD frames, the game's own soft reset
 *   (0x0210DC88). The game ignores that in states 12, 13, 29 and 39 (save, load and the backup
 *   check). TV_PORT_TO_TITLE makes port/tv/system.c skip the logos and intro.
 * The game does not see the buttons until all of them are released.
 */
#define RT_EXIT_SYSTEM 3
#define CHORD_KEYS (PORT_KEY_A | PORT_KEY_B | PORT_KEY_X | PORT_KEY_Y | PORT_KEY_START)
#define RESET_KEYS (PORT_KEY_L | PORT_KEY_R | PORT_KEY_START | PORT_KEY_SELECT)
#define RESET_HOLD 8
#define SYS_STATE_PTR 0x02160204 /* data_02160204: field object manager; main loop state at +0xD7 */
#define SYS_STATE_OFF 0xD7
#define WORK_LOGOS 0x02160140    /* data_02160140 */
#define WORK_CHECK 0x021769FC    /* data_021769fc: the backup check */

static int g_resetHold;    /* frames left of the game's reset keys */
static BOOL g_chordLatch;  /* the chord has acted, and its keys are not all released yet */
static BOOL g_exitSystem;

static void reset_chord(void)
{
    u16 k = hw_input.keys;
    if (g_chordLatch) {
        if (!(k & CHORD_KEYS)) g_chordLatch = FALSE;
        hw_input.keys = (u16)(k & ~CHORD_KEYS);
    } else if ((k & CHORD_KEYS) == CHORD_KEYS) {
        u32 st = ram32(SYS_STATE_PTR);
        u8 state = st ? hw_main_ram[(st + SYS_STATE_OFF) & 0x3FFFFF] : 0;
        g_chordLatch = TRUE;
        hw_input.keys = (u16)(k & ~CHORD_KEYS);
        if (!st || ram32(WORK_LOGOS) || ram32(WORK_TITLE) || ram32(WORK_CHECK)) {
            fprintf(stderr, "reset chord: at the title, out to the system\n");
            g_exitSystem = TRUE;
        } else if (state != 12 && state != 13 && state != 29 && state != 39) {
            fprintf(stderr, "reset chord: back to the title (from state %u)\n", state);
            g_resetHold = RESET_HOLD;
            rt_tv_set_to_title();
            g_tvBlank = TV_BLANK_MAX;
            rt_reset_reload = 1;
        } else {
            fprintf(stderr, "reset chord: not in state %u (save, load, backup check)\n", state);
        }
    }
    if (g_resetHold) {
        g_resetHold--;
        hw_input.keys |= RESET_KEYS;
    }
}

static void apply_script(long frame)
{
    int i;
    for (i = 0; i < g_scriptCount; i++) {
        ScriptLine *L = &g_script[i];
        if (frame < L->first || frame > L->last) continue;
        hw_input.keys |= L->keys;
        if (L->touch) {
            hw_input.penDown = TRUE;
            hw_input.penX = L->tx;
            hw_input.penY = L->ty;
        }
    }
}

static const char *arg_value(int *argc, char **argv, const char *name)
{
    int i;
    for (i = 1; i < *argc - 1; i++) {
        if (strcmp(argv[i], name) == 0) {
            const char *v = argv[i + 1];
            memmove(&argv[i], &argv[i + 2], sizeof(char *) * (size_t)(*argc - i - 2));
            *argc -= 2;
            return v;
        }
    }
    return NULL;
}

#ifdef RH_GAME_MODULE
#include "rt_module.h"

/* Loads the game module of this ROM (docs/build_from_rom.md). The launcher has normally built
 * it; a run with --rom builds a missing one here. load FALSE (--build-game): always build, do
 * not load. RH_GAME_MODULE_FILE names a module to load instead. */
static BOOL game_module(const char *rom, BOOL load)
{
    char path[1100], text[1000];
    const char *file = getenv("RH_GAME_MODULE_FILE");
    if (file != NULL && file[0] != '\0') {
        snprintf(path, sizeof path, "%s", file);
    } else {
        if (!Frontend_GameModulePath(rom, path, sizeof path, text, sizeof text)) {
            Frontend_ErrorBox(text);
            return FALSE;
        }
        if (!load || !Frontend_GameModuleReady(path)) {
            float progress = 0;
            int state, shown = -1;
            fprintf(stderr, "Preparing the game: its program is translated from your ROM for this computer, once "
                            "(about a minute)\n");
            Frontend_GameBuildStart(rom, path);
            while ((state = Frontend_GameBuildPoll(&progress, text, sizeof text)) < 0) {
                int pct = (int)(progress * 100.0f);
                if (pct != shown) fprintf(stderr, "\r  %3d%%  %-50.50s", shown = pct, text), fflush(stderr);
                Platform_SleepNs(50000000ull);
            }
            fprintf(stderr, "\n");
            Frontend_GameBuildFinish();
            if (state != 1) {
                char msg[1100];
                snprintf(msg, sizeof msg, "%s %s", Frontend_Text("The game could not be prepared."), text);
                Frontend_ErrorBox(msg);
                return FALSE;
            }
        }
    }
    if (!load) {
        fprintf(stderr, "the game module: %s\n", path);
        return TRUE;
    }
    if (!rt_module_load(path, text, sizeof text)) {
        Frontend_ErrorBox(text);
        return FALSE;
    }
    return TRUE;
}
#endif

/* RH_STARTLOG=1 prints the time each step of the start takes. */
static void start_log(const char *what)
{
    static u64 t0, last;
    u64 now;
    if (!getenv("RH_STARTLOG")) return;
    now = Platform_TicksNs();
    if (t0 == 0) t0 = last = now;
    fprintf(stderr, "start: %6.0f ms (+%5.0f) %s\n", (double)(now - t0) / 1e6, (double)(now - last) / 1e6, what);
    last = now;
}

/* An option without a value, such as --no-launcher. Removes it from argv; TRUE if it was there. */
static BOOL arg_flag(int *argc, char **argv, const char *name)
{
    int i;
    for (i = 1; i < *argc; i++) {
        if (strcmp(argv[i], name) == 0) {
            memmove(&argv[i], &argv[i + 1], sizeof(char *) * (size_t)(*argc - i - 1));
            (*argc)--;
            return TRUE;
        }
    }
    return FALSE;
}

/* An option with two values, "--name A B". Returns the first and sets *second. */
static const char *arg_value2(int *argc, char **argv, const char *name, const char **second)
{
    int i;
    for (i = 1; i < *argc - 2; i++) {
        if (strcmp(argv[i], name) == 0) {
            const char *v = argv[i + 1];
            *second = argv[i + 2];
            memmove(&argv[i], &argv[i + 3], sizeof(char *) * (size_t)(*argc - i - 3));
            *argc -= 3;
            return v;
        }
    }
    return NULL;
}

/* Save states between frames (docs/pc_runtime.md). A request waits for the first frame boundary
 * where every guest thread is at a safe point, which is nearly always the next one. */
static struct {
    const char *file;      /* for F5 and F7 when slots is off (--state-file) */
    const char *saveAtFile[8]; /* --save-state-at FRAME FILE (repeatable) */
    long saveAt[8];
    int saveAts;
    BOOL wantSave, wantLoad;
    char savePath[1100], loadPath[1100]; /* files for wantSave and wantLoad */
    int saveAuto;          /* FRONTEND_AUTO_* if the save is an autosave, else 0 */
    long waited;
    BOOL slots;            /* rh_pc: F5 and F7 use the menu's quick slot, and autosaves are made */
} g_state;

static void autosave_sync(void);

/* Tells the frontend about a state written or read, if the slots are in use. It shows a notice
 * and, for a save, keeps a picture and deletes old autosaves. */
static void state_notify(BOOL load, const char *path, int autoReason, BOOL ok, const char *err)
{
#ifdef RH_FRONTEND
    if (!g_state.slots) return;
    if (load) Frontend_StateLoaded(path, ok, err);
    else Frontend_StateSaved(path, autoReason, ok, err);
#else
    (void)load, (void)path, (void)autoReason, (void)ok, (void)err;
#endif
}

/* Tries one request. FALSE if it has to be tried again at the next frame. */
static BOOL state_try(BOOL load, const char *path, long *frame, long waited, BOOL notify, int autoReason)
{
    char err[200];
    BOOL ok = load ? savestate_load(path, frame, err, sizeof err) : savestate_save(path, *frame, err, sizeof err);
    if (ok) {
        fprintf(stderr, "save state: %s %s at frame %ld\n", load ? "loaded" : "wrote", path, *frame);
        if (load) {
            g_tvBlank = 0;
            autosave_sync();
        }
        if (notify) state_notify(load, path, autoReason, TRUE, NULL);
        return TRUE;
    }
    if (strncmp(err, "not at a safe point", 19) == 0 && waited < 600) return FALSE;
    fprintf(stderr, "save state: %s: %s\n", path, err);
    if (notify) state_notify(load, path, autoReason, FALSE, err);
    return TRUE;
}

static void state_request(BOOL load, const char *path, int autoReason)
{
    if (load) {
        snprintf(g_state.loadPath, sizeof g_state.loadPath, "%s", path);
        g_state.wantLoad = TRUE;
    } else {
        snprintf(g_state.savePath, sizeof g_state.savePath, "%s", path);
        g_state.saveAuto = autoReason;
        g_state.wantSave = TRUE;
    }
}

static void state_requests(long *frame)
{
    int i;
    for (i = 0; i < g_state.saveAts; i++)
        if (g_state.saveAtFile[i] && *frame >= g_state.saveAt[i] &&
            state_try(FALSE, g_state.saveAtFile[i], frame, *frame - g_state.saveAt[i], FALSE, 0))
            g_state.saveAtFile[i] = NULL;
    if (g_state.wantSave && state_try(FALSE, g_state.savePath, frame, g_state.waited++, TRUE, g_state.saveAuto))
        g_state.wantSave = FALSE;
    if (g_state.wantLoad && state_try(TRUE, g_state.loadPath, frame, g_state.waited++, TRUE, 0)) g_state.wantLoad = FALSE;
    if (!g_state.wantSave && !g_state.wantLoad) g_state.waited = 0;
}

/* The file for F5 and F7: the quick slot's if the slots are in use, else --state-file's. */
static const char *state_quick_path(void)
{
#ifdef RH_FRONTEND
    static char path[1100];
    if (g_state.slots && Frontend_QuickSlotPath(path, sizeof path)) return path;
#endif
    return g_state.file;
}

/*
 * Autosaves: a save state when a battle starts and when the party enters another area. Both wait
 * until the fade in is over.
 * - Battle: the battle HUD (0x02160A74) has existed for AUTO_BATTLE_FRAMES.
 * - Area: the map id (data_02160204 +0x72) has been a new one for AUTO_AREA_FRAMES, with the field
 *   screen up (data_021600AC) and nothing over it (+0x12A bit 1).
 * Loading a state sets the area to the one in it.
 */
#define AUTO_BATTLE_FRAMES 60
#define AUTO_AREA_FRAMES 60
#define WORK_BATTLE 0x02160A74
#define WORK_FIELD_SCREEN 0x021600AC
#define FIELD_MGR_MAP_ID 0x72
#define FIELD_MGR_NESTED 0x12A

static struct {
    u16 lastMap, pendingMap;
    int pendingFrames, battleFrames;
    u16 nameMap;   /* the area that `name` belongs to, or 0 */
    char name[48];
} g_auto;

static BOOL main_ram_ptr(u32 p) { return (p >> 22) == (0x02000000u >> 22); }

static BOOL auto_in_battle(void) { return main_ram_ptr(ram32(WORK_BATTLE)); }

/* The area the party is in, or 0 if it is not in the field. */
static u16 auto_map(void)
{
    u32 mgr = ram32(SYS_STATE_PTR);
    if (!main_ram_ptr(mgr) || !main_ram_ptr(ram32(WORK_FIELD_SCREEN)) || auto_in_battle()) return 0;
    if (hw_main_ram[(mgr + FIELD_MGR_NESTED) & 0x3FFFFF] & 2) return 0;
    return ram16(mgr + FIELD_MGR_MAP_ID);
}

/*
 * The area's name: message `map` of the place names, resource 3 of the field screen
 * (func_02044820). A message file has a table size, {id, offset} pairs ending with id 0, and the
 * text. In the text 0 is a space, 0x21 to 0x7E are ASCII, 0xFA to 0xFE take one more byte, 0xFF
 * ends it. FALSE if there is none. This reads the game's memory, so check every address.
 */
#define FIELD_SCREEN_PLACE_NAMES 0xA8
#ifdef RH_FRONTEND
/* The Spanish translation's codes 0x10 to 0x1F in Latin-1, 0 not known */
static const u8 k_spanish[16] = {0xE1, 0xE9, 0xED, 0xF3, 0xFA, 0xFC, 0xF1, 0xA1, 0xC1, 0xC9, 0xCD, 0xD3, 0xDA, 0, 0, 0xBF};
#endif
static BOOL auto_area_name(u16 map, char *out, size_t n)
{
    u32 scr = ram32(WORK_FIELD_SCREEN), file, data, header, entry, text = 0;
    size_t len = 0;
    int i;
    out[0] = 0;
    if (!map || !main_ram_ptr(scr)) return FALSE;
    file = ram32(scr + FIELD_SCREEN_PLACE_NAMES);
    if (!main_ram_ptr(file)) return FALSE;
    data = ram32(file);
    if (!main_ram_ptr(data)) return FALSE;
    header = ram32(data);
    if (header < 4 || header > 0x10000) return FALSE;
    for (i = 0, entry = data + 4; i < 4096; i++, entry += 8) {
        u32 id = ram32(entry);
        if (id == 0) return FALSE;
        if (id == map) {
            text = data + 4 + header + ram32(entry + 4);
            break;
        }
    }
    if (!main_ram_ptr(text)) return FALSE;
    for (i = 0; i < 128 && len + 1 < n; i++) {
        u8 c = hw_main_ram[(text + (u32)i) & 0x3FFFFF];
        if (c == 0xFF) break;
        if (c >= 0xFA) { /* FD 00 is a line break; the other two-byte codes are skipped */
            if (c == 0xFD && hw_main_ram[(text + (u32)i + 1) & 0x3FFFFF] == 0 && len > 0 && out[len - 1] != ' ') out[len++] = ' ';
            i++;
        } else if (c == 0) {
            if (len > 0 && out[len - 1] != ' ') out[len++] = ' ';
        } else if (c >= 0x21 && c <= 0x7E) {
            out[len++] = (char)c;
        }
#ifdef RH_FRONTEND
        else if (c == 0x20) { /* the Spanish translation's space */
            if (len > 0 && out[len - 1] != ' ') out[len++] = ' ';
        } else if (c >= 0x10 && c < 0x20 && k_spanish[c - 0x10] && len + 2 < n) { /* and letters, as UTF-8 */
            out[len++] = (char)(0xC0 | k_spanish[c - 0x10] >> 6);
            out[len++] = (char)(0x80 | (k_spanish[c - 0x10] & 0x3F));
        }
#endif
    }
    while (len > 0 && out[len - 1] == ' ') len--;
    out[len] = 0;
    return len > 0;
}

/* Remembers the name of the current area while the field screen exists, so that a battle's
 * autosave has it too. */
static void auto_area_keep(void)
{
    u32 mgr = ram32(SYS_STATE_PTR);
    u16 map = main_ram_ptr(mgr) ? ram16(mgr + FIELD_MGR_MAP_ID) : 0;
    char name[48];
    if (!map || map == g_auto.nameMap) return;
    if (auto_area_name(map, name, sizeof name)) {
        memcpy(g_auto.name, name, sizeof name);
        g_auto.nameMap = map;
        if (getenv("RH_AUTOLOG")) fprintf(stderr, "autosave: area %u is %s\n", map, name);
    }
}

static void autosave_sync(void)
{
    /* also in a battle, after which the party is back in this area */
    u32 mgr = ram32(SYS_STATE_PTR);
    u16 map = main_ram_ptr(mgr) ? ram16(mgr + FIELD_MGR_MAP_ID) : 0;
    if (map) g_auto.lastMap = map;
    g_auto.pendingFrames = 0;
    g_auto.battleFrames = auto_in_battle() ? AUTO_BATTLE_FRAMES + 1 : 0;
}

/* Called at the end of every frame. state_requests then writes the save at once. */
static void autosave_watch(void)
{
#ifdef RH_FRONTEND
    char path[1100];
    u16 map;
    int reason = 0;
    if (!g_state.slots || !Port_GetConfig()->autosave) return;
    auto_area_keep();
    if (auto_in_battle()) {
        if (g_auto.battleFrames <= AUTO_BATTLE_FRAMES && ++g_auto.battleFrames == AUTO_BATTLE_FRAMES)
            reason = FRONTEND_AUTO_BATTLE;
        g_auto.pendingFrames = 0;
    } else {
        g_auto.battleFrames = 0;
        map = auto_map();
        if (!map || map == g_auto.lastMap) {
            g_auto.pendingFrames = 0;
        } else {
            if (map != g_auto.pendingMap) g_auto.pendingMap = map, g_auto.pendingFrames = 0;
            if (++g_auto.pendingFrames >= AUTO_AREA_FRAMES) {
                g_auto.lastMap = map;
                g_auto.pendingFrames = 0;
                reason = FRONTEND_AUTO_AREA;
            }
        }
    }
    /* the player's own requests go first */
    if (reason && !g_state.wantSave && !g_state.wantLoad && Frontend_AutosaveNextPath(reason, path, sizeof path)) {
        fprintf(stderr, "autosave: %s\n", reason == FRONTEND_AUTO_BATTLE ? "a battle" : "a new area");
        {
            u32 mgr = ram32(SYS_STATE_PTR);
            u16 now = main_ram_ptr(mgr) ? ram16(mgr + FIELD_MGR_MAP_ID) : 0;
            Frontend_AutosaveSetArea(path, now && now == g_auto.nameMap ? g_auto.name : "");
        }
        state_request(FALSE, path, reason);
    }
#endif
}

#ifdef RH_FRONTEND
/* For the save state menu: saves while the game is paused, at the same point as the end of a
 * frame. Returns 1 if saved, 0 if it failed, -1 if it has to wait for a safe point. */
static long *g_menuFrame;

static int menu_save(const char *path)
{
    char err[200];
    if (savestate_save(path, *g_menuFrame + 1, err, sizeof err)) {
        fprintf(stderr, "save state: wrote %s at frame %ld\n", path, *g_menuFrame + 1);
        state_notify(FALSE, path, 0, TRUE, NULL);
        return 1;
    }
    if (strncmp(err, "not at a safe point", 19) == 0) {
        state_request(FALSE, path, 0);
        return -1;
    }
    fprintf(stderr, "save state: %s: %s\n", path, err);
    state_notify(FALSE, path, 0, FALSE, err);
    return 0;
}

static void menu_load(const char *path) { state_request(TRUE, path, 0); }
#endif

/* RH_RAWAUDIO=FILE records the samples given to the host. RH_AUDCAP=FIRST,LAST keeps those of
 * frames FIRST to LAST and then prints them as lines "[rhdc] cap " of 32 stereo samples in hex,
 * for the Dreamcast, which has no file to write. */
long g_rawFrame; /* the frame being run (dc_sample.c) */
static void raw_audio(const s16 *buf, int n)
{
    static FILE *raw;
    static int on = -1;
    static long capFirst, capLast;
    static u32 *cap;
    static int capN, capMax;
    if (on < 0) {
        const char *c = getenv("RH_AUDCAP");
        on = getenv("RH_RAWAUDIO") != NULL;
        if (on) raw = fopen(getenv("RH_RAWAUDIO"), "wb");
        if (c && sscanf(c, "%ld,%ld", &capFirst, &capLast) == 2 && capLast >= capFirst) {
            capMax = (int)(capLast - capFirst + 2) * 600;
            cap = (u32 *)malloc((size_t)capMax * 4);
        }
    }
    if (raw && n > 0) fwrite(buf, 4, (size_t)n, raw);
    if (cap && g_rawFrame >= capFirst) {
        if (g_rawFrame <= capLast) {
            int k;
            for (k = 0; k < n && capN < capMax; k++)
                cap[capN++] = (u16)buf[k * 2] | ((u32)(u16)buf[k * 2 + 1] << 16);
        } else {
            int k;
            for (k = 0; k < capN; k++)
                printf((k & 31) == 0 ? "[rhdc] cap %08lX" : (k & 31) == 31 || k == capN - 1 ? " %08lX\n" : " %08lX",
                       (unsigned long)cap[k]);
            printf("[rhdc] cap end %d\n", capN);
            free(cap);
            cap = NULL;
        }
    }
}

#ifdef RT_AUDIO_QUEUE
static int g_audioRate; /* the host's rate once the frame loop runs; 0 before */
/* Samples dropped from the mixer's ring past RT_AUDIO_MIXER_MAX, for the Dreamcast's readout. */
u32 g_audioCut;

/* RH_AUDTRACE=FIRST,LAST records for each frame: the time since FIRST and the lateness
 * (microseconds), the levels of the mixer's ring and the host's queue, and the samples cut,
 * samples of silence and lines held. Printed after LAST, since printing earlier would change the
 * timing. */
static void audio_trace(long frame, int have)
{
    enum { COLS = 8 };
    static int init;
    static long first = -1, last;
    static s32 (*rec)[COLS];
    static int n;
    static u64 t0;
    if (!init) {
        const char *c = getenv("RH_AUDTRACE");
        init = 1;
        if (!c || sscanf(c, "%ld,%ld", &first, &last) != 2 || last < first) first = -1;
    }
    if (first < 0 || frame < first) return;
    if (frame <= last) {
        u64 now = Platform_TicksNs();
        if (!rec) {
            rec = (s32 (*)[COLS])malloc((size_t)(last - first + 1) * sizeof *rec);
            if (!rec) {
                first = -1;
                return;
            }
            t0 = now;
        }
        rec[n][0] = (s32)frame;
        rec[n][1] = (s32)((now - t0) / 1000u);
        rec[n][2] = (s32)(((s64)now - (s64)Port_FrameDueNs()) / 1000);
        rec[n][3] = have;
        rec[n][4] = Platform_AudioQueuedFrames();
        rec[n][5] = (s32)g_audioCut;
#ifdef _arch_dreamcast
        {
            extern u32 gDcAudioPad;
            rec[n][6] = (s32)gDcAudioPad;
        }
#else
        rec[n][6] = 0;
#endif
#ifdef RT_GOVERNOR
        {
            extern u32 g_govHeld;
            rec[n][7] = (s32)g_govHeld;
        }
#else
        rec[n][7] = 0;
#endif
        n++;
    } else if (rec) {
        int k;
        printf("[rhdc] at frame us late_us mix queue cut silence held\n");
        for (k = 0; k < n; k++)
            printf("[rhdc] at %ld %ld %ld %ld %ld %ld %ld %ld\n", (long)rec[k][0], (long)rec[k][1], (long)rec[k][2],
                   (long)rec[k][3], (long)rec[k][4], (long)rec[k][5], (long)rec[k][6], (long)rec[k][7]);
        free(rec);
        rec = NULL;
        first = -1;
    }
}

/* Fills the host's queue up to RT_AUDIO_QUEUE samples from the `have` samples of the mixer's
 * ring. */
static int audio_fill(s16 *buf, int rate, int have)
{
    int n = RT_AUDIO_QUEUE - Platform_AudioQueuedFrames();
    /* The resampler can take more samples than it gives, because the two rates differ and it
     * corrects the level by up to 0.5%. A few samples are therefore left over. If the ring ran
     * out, the padding would be heard as a click. */
    if (n > have - 2 - have / 64) n = have - 2 - have / 64;
    if (n > 4096) n = 4096;
    if (n <= 0) return 0;
    n = sound_pull(buf, n, rate);
    Platform_AudioQueue(buf, n);
    return n;
}

/* Refills the host's queue within a frame (called by sched.c after the mixer has run), once the
 * host has taken a piece of 1024 samples from it. If it were only filled at the end of a frame, a
 * long frame could empty it, although the mixer's ring still holds sound. */
void rt_audio_topup(void)
{
    static s16 buf[4096 * 2];
    int have, n;
    u32 under;
    if (!g_audioRate || Platform_AudioQueuedFrames() > RT_AUDIO_QUEUE - 1024) return;
    sound_stats(&have, &under);
    n = audio_fill(buf, g_audioRate, have);
    raw_audio(buf, n);
}
#else
void rt_audio_topup(void) {}
#endif

int main(int argc, char **argv)
{
    PortConfig cfg;
    const char *rom = arg_value(&argc, argv, "--rom");
    const char *save = arg_value(&argc, argv, "--save");
    const char *saveType = arg_value(&argc, argv, "--save-type");
    const char *frames = arg_value(&argc, argv, "--run-frames");
    const char *shot = arg_value(&argc, argv, "--shot");
    const char *shotEvery = arg_value(&argc, argv, "--shot-every");
    const char *shotFrom = arg_value(&argc, argv, "--shot-from");
    const char *script = arg_value(&argc, argv, "--script");
    const char *fast = arg_value(&argc, argv, "--fast");
    const char *bot = arg_value(&argc, argv, "--bot");
    const char *botUntil = arg_value(&argc, argv, "--bot-until");
    const char *botFrom = arg_value(&argc, argv, "--bot-from");
    const char *botExplore = arg_value(&argc, argv, "--bot-explore");
    const char *record = arg_value(&argc, argv, "--record");
    const char *loadState = arg_value(&argc, argv, "--load-state");
    const char *stateFile = arg_value(&argc, argv, "--state-file");
    const char *statesDir = arg_value(&argc, argv, "--states-dir");
    const char *saveAtFile = NULL, *saveAt;
    int audioRate;
    long frame = 0, maxFrames = frames ? atol(frames) : 0;
    static s16 audio[4096 * 2];
#ifdef RH_FRONTEND
    /* The launcher (port/frontend) runs if nothing says what to run: no --rom, RH_ROM or
     * --no-launcher, and no option of a scripted run. */
    static char launcherRom[1024];
    BOOL noLauncher = arg_flag(&argc, argv, "--no-launcher");
    BOOL scripted, launcher, relaunch = FALSE;
#endif
#ifdef RH_GAME_MODULE
    /* --build-game: build the game module and exit */
    BOOL buildGame = arg_flag(&argc, argv, "--build-game");
#endif

    while ((saveAt = arg_value2(&argc, argv, "--save-state-at", &saveAtFile)) != NULL && g_state.saveAts < 8) {
        g_state.saveAt[g_state.saveAts] = atol(saveAt);
        g_state.saveAtFile[g_state.saveAts++] = saveAtFile;
    }
#ifdef RH_FRONTEND
    scripted = frames || script || bot || fast || record || loadState || shot || g_state.saveAts > 0;
    launcher = !rom && !getenv("RH_ROM") && !noLauncher && !scripted;
#ifdef RH_GAME_MODULE
    if (buildGame) launcher = FALSE;
#endif
    Port_DefaultConfig(&cfg);
    if (launcher) { /* defaults for a player, not for scripted runs */
        cfg.layout = COMPOSITOR_LAYOUT_TV;
        cfg.tvScale = cfg.internalScale = 0; /* 0 = choose the resolution automatically */
        cfg.frameRate = PORT_FRAMERATE_DISPLAY;
    }
    /* the settings are in the app's folder (%LOCALAPPDATA%\RadiantHistoria) */
    if (Frontend_SettingsPath() != NULL) Port_SetDefaultConfigPath(Frontend_SettingsPath());
    if (!Port_ParseConfig(&cfg, argc, argv)) {
        Port_PrintUsage(argv[0]);
        return 1;
    }
    if (!rom) rom = getenv("RH_ROM");
    if (!rom && noLauncher && cfg.rom[0]) rom = cfg.rom; /* the ROM chosen in the launcher */
    if (!rom) rom = "baserom.nds";
    /* The save is in the app's folder too. A scripted run uses ./rh.sav, so that a test never
     * overwrites the player's save. */
    if (!save && !scripted) save = Frontend_SavePath();
    if (!save) save = "rh.sav";
    rt_xbox_buttons = cfg.xboxButtons; /* loading the ROM applies it */
    if (!launcher && !boot_load_rom(rom)) {
        fprintf(stderr, "cannot load the Radiant Historia (USA) ROM from '%s' (use --rom PATH)\n", rom);
        return 1;
    }
    if (scripted) cfg.pauseUnfocused = FALSE; /* a scripted run never pauses */
#ifdef RH_GAME_MODULE
    if (buildGame) return game_module(rom, FALSE) ? 0 : 1;
    if (!launcher && !game_module(rom, TRUE)) return 1;
#endif
#else
    if (!rom) rom = getenv("RH_ROM");
    if (!rom) rom = "baserom.nds";
    if (!save) save = "rh.sav";
    if (!boot_load_rom(rom)) {
        fprintf(stderr, "cannot load the Radiant Historia (USA) ROM from '%s' (use --rom PATH)\n", rom);
        return 1;
    }

    Port_DefaultConfig(&cfg);
    if (!Port_ParseConfig(&cfg, argc, argv)) {
        Port_PrintUsage(argv[0]);
        return 1;
    }
#endif
    cfg.noDataRoot = TRUE;
    if (fast && atoi(fast)) cfg.frameNs = 1;
    if (script) load_script(script);
    if (record) g_record = fopen(record, "w");
    if (bot) {
        g_bot.on = TRUE;
        g_bot.rng = (u32)atol(bot) * 2654435761u + 1;
        g_botUntil = botUntil ? atol(botUntil) : 0;
        if (botFrom) g_botFrom = atol(botFrom);
        g_botExplore = botExplore && atoi(botExplore) != 0;
        g_botShotPrefix = shot;
    }
#ifdef RH_HW_RENDERER
    Port_SetTvSideMax(HW_TV_SIDE_MAX); /* before Port_Init, which makes the window to fit */
#endif
    if (!Port_Init(&cfg)) return 1;
#ifdef RH_FRONTEND
    Port_SetTvScaleMax(HW_TV_MAX_SCALE);
    Port_SetPauseMenu(TRUE); /* Esc opens the pause menu instead of quitting */
    if (!Frontend_Init()) fprintf(stderr, "the menus could not start; Esc quits\n"), Port_SetPauseMenu(FALSE);
    if (launcher) {
        if (!Frontend_RunLauncher(launcherRom, sizeof launcherRom)) {
            Frontend_Shutdown();
            Port_Shutdown();
            return 0;
        }
        start_log("the launcher's Start Game");
        rom = launcherRom;
        rt_xbox_buttons = Port_GetConfig()->xboxButtons;
        if (!boot_load_rom(rom)) {
            fprintf(stderr, "cannot load the Radiant Historia (USA) ROM from '%s'\n", rom);
            Frontend_Shutdown();
            Port_Shutdown();
            return 1;
        }
        start_log("ROM loaded");
#ifdef RH_GAME_MODULE
        if (!game_module(rom, TRUE)) {
            Frontend_Shutdown();
            Port_Shutdown();
            return 1;
        }
#endif
    }
#endif
    start_log("game module loaded");
    audioRate = Platform_AudioOpen(48000);
    start_log("audio open");

    boot_direct();
    backup_reset(save, saveType ? atoi(saveType) : BACKUP_EEPROM_64K);
    rt_init_cpu_fibers();
    rt_trace_init();
    sched_init();
    if (getenv("RH_SELFTEST")) {
        m9_wr16(&rt_cpu9, 0x04000184, 0xC408);
        fprintf(stderr, "selftest fifocnt=%08X dtcm=%08X\n", m9_rd16u(&rt_cpu9, 0x04000184), rt_dtcm_base);
    }
    g_state.file = stateFile ? stateFile : "rh.state";
#ifdef RH_FRONTEND
    /* The save state slots, autosaves and screenshots are in the app's folder, like the save. A
     * scripted run has no slots or autosaves unless it is given a --states-dir. */
    if (statesDir) Frontend_SetStatesDir(statesDir);
    g_state.slots = !stateFile && (statesDir || !scripted) && Frontend_StatesDir() != NULL;
    if (g_state.slots) Frontend_SetStateHooks(menu_save, menu_load);
    {
        u8 crc[2];
        boot_rom_read(crc, 0x15E, 2);
        Frontend_SetGameRom(crc[0] | crc[1] << 8);
    }
    g_menuFrame = &frame;
    if (!scripted && Frontend_ScreenshotDir() != NULL) Port_SetScreenshotDir(Frontend_ScreenshotDir());
#else
    (void)statesDir;
#endif
    if (loadState) {
        char err[200];
        if (!savestate_load(loadState, &frame, err, sizeof err)) {
            fprintf(stderr, "cannot load save state %s: %s\n", loadState, err);
            return 1;
        }
        fprintf(stderr, "save state: loaded %s (frame %ld)\n", loadState, frame);
        g_tvBlank = 0;
        autosave_sync();
    }

    start_log("boot done");
    while (Port_IsRunning()) {
        const PortHostInput *in;
        if (frame < 4 || frame == 30 || frame == 120) start_log(frame < 4 ? "a frame begins" : frame == 30 ? "frame 30" : "frame 120");
        const PortTouch *t;
        u64 hostT0;
        g_rawFrame = frame;
        {
            /* The word that RH_MIXCAP (sound.c) keeps with each frame: the lines held so far, or
             * with RH_MIXCAPWORD=ADDR (hex) the game's word at ADDR, or with RH_MIXCAPWORD=1 how
             * late the frame starts, in microseconds (Port_FrameDueNs) */
            static int wordInit;
            static u32 wordAddr;
            u32 word = 0;
            if (!wordInit) {
                wordInit = 1;
                if (getenv("RH_MIXCAPWORD")) wordAddr = (u32)strtoul(getenv("RH_MIXCAPWORD"), NULL, 16);
            }
#ifdef RT_GOVERNOR
            {
                extern u32 g_govHeld;
                word = g_govHeld;
            }
#endif
            if (wordAddr == 1)
                word = (u32)(s32)(((s64)Platform_TicksNs() - (s64)Port_FrameDueNs()) / 1000);
            else if (wordAddr)
                word = RT_LD32(hw_main_ram + (wordAddr & (HW_MAIN_RAM_SIZE - 4)));
            sound_mixcap_frame(frame, word);
        }
#ifdef RH_HW_RENDERER
        {
            /* RH_RENDERER_TOGGLE=F1,F2,...: presses F6 at those frames, for tests */
            const char *t = getenv("RH_RENDERER_TOGGLE");
            while (t && *t) {
                if (strtoul(t, NULL, 10) == (unsigned long)frame)
                    Port_NextRenderer();
                t = strchr(t, ',');
                if (t) t++;
            }
        }
        /* applies the renderer chosen (--renderer, F6, the settings), its filter and scale */
        GlGpu_Frame();
        /* the hardware renderer draws the tv screen's 2D at 320x240 and its 3D at its own scale */
        hw_tv_scale = GlGpu_Active() == PORT_RENDERER_HARDWARE ? 1 : Port_GetTvScale();
        hw_precise_geom = !Port_GetConfig()->dsRounding; /* from the next geometry command on */
        hw_guard_band = Port_GetConfig()->guardBand;
        /* --frame-rate: keep the lists, and draw a frame in between before each present */
        hw_interp = GlGpu_Active() == PORT_RENDERER_HARDWARE && (Port_GetConfig()->frameRate != 0 || GlGpu_Motion());
        /* FSR 3 and 4 need motion; without a frame rate set, no pictures in between (hw.h) */
        hw_motion = GlGpu_Motion() ? (Port_GetConfig()->frameRate != 0 ? 1 : 3) : 0;
        hw_interp_flat = auto_in_battle(); /* a battle's sprites move with its world (hw.h) */
        hw_interp_event = !TvFieldDual_Shown() ? 0
                          : TvFieldDual_Panning() ? HW_INTERP_EVENT | HW_INTERP_EVENT_PAN : HW_INTERP_EVENT;
        Port_SetPresentHook(gpu3d_interp_present);
        /* the aspect setting, from the next frame on */
        hw_tv_side = Port_GetTvSide();
        rt_tv_set_side(hw_tv_side, Port_GetConfig()->ui == PORT_UI_EXPANDED);
#else
        hw_tv_scale = Port_GetTvScale(); /* --hires and F4, from the next frame on */
#endif
#ifdef RH_FRONTEND
        /* for the software renderer; the hardware renderers read the setting themselves */
        hw_tex_filter = Port_GetConfig()->textureFilter;
        sound_set_gains(Port_GetConfig()->musicVolume, Port_GetConfig()->sfxVolume);
#endif
        sched_frame();
        {
            extern u64 g_frameStartNs;
            g_hostNs[2] += Platform_TicksNs() - g_frameStartNs;
        }
#ifndef HW_GPU_EXTERNAL /* otherwise the backend draws the screens (hw.h) */
        if (!hw_accel) { /* a hardware renderer composes the screens */
            memcpy(Port_GetFramebuffer(PORT_SCREEN_TOP), gpu2d_framebuffer(0), 256 * 192 * 2);
            memcpy(Port_GetFramebuffer(PORT_SCREEN_BOTTOM), gpu2d_framebuffer(1), 256 * 192 * 2);
        }
#endif
        hostT0 = Platform_TicksNs();
        tv_frame();
        if (shot && maxFrames && frame == maxFrames - 1) Platform_RequestScreenshot(shot);
        if (shot && shotEvery && atol(shotEvery) > 0 && frame % atol(shotEvery) == 0 &&
            (!shotFrom || frame >= atol(shotFrom))) {
            char path[512];
            snprintf(path, sizeof path, "%s_%06ld.bmp", shot, frame);
            Platform_RequestScreenshot(path);
        }
        Port_VBlank();
        g_hostNs[0] += Platform_TicksNs() - hostT0;
        hostT0 = Platform_TicksNs();
        in = Port_GetHostInput();
#ifdef RH_FRONTEND
        if (getenv("RH_KEY_AT")) Frontend_TestKeysAt(frame);
        /* RH_UI_PAUSE_AT=FRAME opens the pause menu at that frame, for tests */
        if (getenv("RH_UI_PAUSE_AT") && atol(getenv("RH_UI_PAUSE_AT")) == frame)
            ((PortHostInput *)in)->hotkeys |= PORT_HOTKEY_MENU;
        if (in->hotkeys & PORT_HOTKEY_MENU) {
            int r = Frontend_PauseMenu();
            if (r == FRONTEND_QUIT_TO_LAUNCHER) relaunch = TRUE;
            if (r != FRONTEND_RESUME) break;
        }
        if ((in->hotkeys & PORT_HOTKEY_SAVE_STATE) && g_state.slots && !Frontend_MayQuickSave())
            ((PortHostInput *)in)->hotkeys &= ~PORT_HOTKEY_SAVE_STATE;
#endif
        if (in->hotkeys & PORT_HOTKEY_SAVE_STATE) state_request(FALSE, state_quick_path(), 0);
        if (in->hotkeys & PORT_HOTKEY_LOAD_STATE) state_request(TRUE, state_quick_path(), 0);
#ifdef RH_FRONTEND
        if (g_state.slots && (in->hotkeys & PORT_HOTKEY_PREV_SLOT)) Frontend_ChangeQuickSlot(-1);
        if (g_state.slots && (in->hotkeys & PORT_HOTKEY_NEXT_SLOT)) Frontend_ChangeQuickSlot(1);
#endif
        t = Port_GetTouch();
        hw_input.keys = in->keys;
        rt_tv_set_stick(in->stickX, in->stickY); /* analog movement (port/tv/system.c) */
#ifdef PORT_XBOX_BUTTONS
        /* In battle (the battle HUD at 0x02160A74 exists) the pad's X and Y follow their labels,
         * except while a dialogue shows its skip badge, where the top button skips as in the
         * field. */
        gPortXYByLabel = rt_xbox_buttons && (ram32(0x02160A74) >> 24) == 0x02 && rt_tv_skip == 0;
        if (rt_tv_skip) rt_tv_skip--;
#endif
        hw_input.lidClosed = in->lidClosed;
        hw_input.penDown = t->down;
        hw_input.penX = t->x;
        hw_input.penY = t->y;
        apply_script(frame + 1);
        if (g_bot.on && (!g_botUntil || frame + 1 < g_botUntil)) bot_step(frame + 1);
        reset_chord();
        if (g_record) record_keys(frame + 1);
#ifdef RT_AUDIO_QUEUE
        /* The host takes sound in pieces larger than a frame, so its queue is filled up to
         * RT_AUDIO_QUEUE every frame, and during frames by rt_audio_topup. When frames run fast,
         * as after a load, the ring's oldest samples past RT_AUDIO_MIXER_MAX are dropped. Fill
         * the queue first, or samples it has room for are lost. */
        if (audioRate) {
            int have, n;
            u32 under;
            sound_stats(&have, &under);
            {
                /* RH_AUDLOG=1 logs the mixer's side: samples dropped past RT_AUDIO_MIXER_MAX, the
                 * ring running dry, and frames over 20 ms. dc_platform.c logs the AICA's. */
                static int log = -1;
                static u32 underLast;
                static u64 tLast;
                u64 t = Platform_TicksNs();
                if (log < 0) log = getenv("RH_AUDLOG") ? atoi(getenv("RH_AUDLOG")) : 0;
                if (log > 0) {
                    if (under != underLast) printf("[rhdc] aud U frame %ld %lu\n", frame, (unsigned long)(under - underLast));
                    if (tLast && t - tLast > 20000000u)
                        printf("[rhdc] aud F frame %ld %lu ms mix %d q %d\n", frame, (unsigned long)((t - tLast) / 1000000u),
                               have, Platform_AudioQueuedFrames());
                }
                underLast = under;
                tLast = t;
            }
            g_audioRate = audioRate;
            audio_trace(frame, have);
            n = audio_fill(audio, audioRate, have);
            sound_stats(&have, &under);
            if (have > RT_AUDIO_MIXER_MAX) {
                static s16 drop[4096 * 2];
                static int log = -1;
                if (log < 0) log = getenv("RH_AUDLOG") ? atoi(getenv("RH_AUDLOG")) : 0;
                if (log > 0) printf("[rhdc] aud D frame %ld drop %d\n", frame, have - RT_AUDIO_MIXER_MAX);
                g_audioCut += (u32)(have - RT_AUDIO_MIXER_MAX);
                while (have > RT_AUDIO_MIXER_MAX) {
                    int k = have - RT_AUDIO_MIXER_MAX < 4096 ? have - RT_AUDIO_MIXER_MAX : 4096;
                    sound_pull(drop, k, 0);
                    have -= k;
                }
            }
#else
        if (audioRate) {
            int n = audioRate / 60;
            int queued = Platform_AudioQueuedFrames();
            if (queued > audioRate / 8) n -= n / 50;
            if (queued < audioRate / 30) n += n / 50;
            if (n > 4096) n = 4096;
            n = sound_pull(audio, n, audioRate);
            if (queued < audioRate / 4) Platform_AudioQueue(audio, n); /* fast-forward: drop it */
#endif
            raw_audio(audio, n);
        }
        backup_flush();
        g_hostNs[1] += Platform_TicksNs() - hostT0;
        {
            /* RH_RAMDUMP=FRAME[,FRAME...]: writes the 4 MB of main RAM to ram_FRAME.bin */
            static long ramDumpAt[16];
            static int ramDumps = -1, k;
            if (ramDumps < 0) {
                const char *e = getenv("RH_RAMDUMP");
                ramDumps = 0;
                while (e && *e && ramDumps < 16) {
                    char *end;
                    ramDumpAt[ramDumps++] = strtol(e, &end, 10);
                    e = end;
                    if (*e == ',') e++; else break;
                }
            }
            for (k = 0; k < ramDumps; k++) {
                char path[64];
                FILE *f;
                if (ramDumpAt[k] != frame) continue;
                snprintf(path, sizeof path, "ram_%06ld.bin", frame);
                f = fopen(path, "wb");
                if (f) { fwrite(hw_main_ram, 1, HW_MAIN_RAM_SIZE, f); fclose(f); }
            }
        }
        if (getenv("RH_DUMP3D") && atol(getenv("RH_DUMP3D")) == frame) {
            /* RH_DUMP3D=FRAME: the 3D layer as PPM (color) and PGM (alpha), and the 2D registers */
            FILE *f = fopen("layer3d.ppm", "wb"), *g = fopen("layer3d_alpha.pgm", "wb");
            int y, x;
            if (f && g) {
                fprintf(f, "P6 256 192 255\n");
                fprintf(g, "P5 256 192 31\n");
                for (y = 0; y < 192; y++) {
                    u16 col[256];
                    u8 al[256];
                    gpu3d_get_line(y, col, al);
                    for (x = 0; x < 256; x++) {
                        u8 rgb[3] = {(u8)((col[x] & 31) << 3), (u8)(((col[x] >> 5) & 31) << 3), (u8)(((col[x] >> 10) & 31) << 3)};
                        fwrite(rgb, 1, 3, f);
                    }
                    fwrite(al, 1, 256, g);
                }
            }
            if (f) fclose(f);
            if (g) fclose(g);
            for (x = 0; x < 0x70; x += 4)
                fprintf(stderr, "A %08X=%08X  B %08X=%08X\n", 0x04000000 + x, gpu2d_read32(0x04000000 + x),
                        0x04001000 + x, gpu2d_read32(0x04001000 + x));
            fprintf(stderr, "DISP3DCNT=%08X VRAMCNT=%08X %08X %08X\n", gpu3d_read32(0x04000060),
                    vram_read32(0x04000240), vram_read32(0x04000244), vram_read32(0x04000248));
            for (x = 0; x < 128; x++) { /* visible OBJs of both engines */
                int e;
                for (e = 0; e < 2; e++) {
                    const u8 *o = hw_oam + e * 0x400 + x * 8;
                    u16 a0 = (u16)(o[0] | (o[1] << 8)), a1 = (u16)(o[2] | (o[3] << 8)), a2 = (u16)(o[4] | (o[5] << 8));
                    if ((a0 & 0x0300) == 0x0200) continue; /* disabled */
                    fprintf(stderr, "OBJ %c%3d attr0=%04X attr1=%04X attr2=%04X\n", e ? 'B' : 'A', x, a0, a1, a2);
                }
            }
        }
        frame++;
        autosave_watch();
        state_requests(&frame);
        if (maxFrames && frame >= maxFrames) break;
        if (g_exitSystem) break;
        if (getenv("RH_TRACE") ? (frame % 30) == 0 : (frame % 600) == 0) {
            static u64 lastNs, profBase[4], hostBase[3]; /* totals at the last status line */
            static long lastFrame;
            u64 now = Platform_TicksNs();
            extern u64 g_prof[4];
            extern int g_profOn;
            if (lastNs) {
                double fr = (double)(frame - lastFrame);
                int buffered;
                u32 underflows;
                sound_stats(&buffered, &underflows);
                fprintf(stderr, "speed: %.1f fps; audio ring %d, silent samples %u\n",
                        fr * 1e9 / (double)(now - lastNs), buffered, underflows);
#ifndef _arch_dreamcast
                if (rt_gx_port_hit | rt_gx_port_miss)
                    fprintf(stderr, "gx ports: %u stores at the translator's address, %u elsewhere\n", rt_gx_port_hit,
                            rt_gx_port_miss);
#endif
#ifdef RT_ROM_STREAM
                {
                    extern u32 boot_rom_misses;
                    fprintf(stderr, "  cartridge blocks read so far %u\n", boot_rom_misses);
                }
#endif
                if (g_profOn)
                    fprintf(stderr, "  per frame ms: arm9 %.2f arm7 %.2f 2d %.2f 3d %.2f present %.2f input+audio %.2f, sched_frame %.2f\n",
                            (g_prof[0] - profBase[0]) / fr / 1e6, (g_prof[1] - profBase[1]) / fr / 1e6,
                            (g_prof[2] - profBase[2]) / fr / 1e6, (g_prof[3] - profBase[3]) / fr / 1e6,
                            (g_hostNs[0] - hostBase[0]) / fr / 1e6, (g_hostNs[1] - hostBase[1]) / fr / 1e6,
                            (g_hostNs[2] - hostBase[2]) / fr / 1e6);
            }
            memcpy(profBase, g_prof, sizeof profBase);
            memcpy(hostBase, g_hostNs, sizeof hostBase);
            lastNs = now;
            lastFrame = frame;
            fprintf(stderr, "frame %ld: arm9 %llu instrs at %08X (%s)%s, arm7 %llu at %08X (%s)%s\n", frame,
                    (unsigned long long)rt_cpu9.instrs, rt_cpu9.lastPc,
                    rt_func_name(&rt_cpu9, rt_cpu9.lastPc & 0x7FFFFFFF), rt_cpu9.halted ? " halted" : "",
                    (unsigned long long)rt_cpu7.instrs, rt_cpu7.lastPc,
                    rt_func_name(&rt_cpu7, rt_cpu7.lastPc & 0x7FFFFFFF), rt_cpu7.halted ? " halted" : "");
            fprintf(stderr, "  DISPCNT A=%08X B=%08X POWCNT1=%08X IE9=%08X IF9=%08X IME9=%u IE7=%08X IF7=%08X\n",
                    gpu2d_read32(0x04000000), gpu2d_read32(0x04001000), gpu2d_read32(0x04000304),
                    io_read32(0, 0x04000210), io_read32(0, 0x04000214), io_read32(0, 0x04000208),
                    io_read32(1, 0x04000210), io_read32(1, 0x04000214));
            fflush(stderr);
        }
    }
    if (g_record) {
        record_flush(frame);
        fclose(g_record);
    }
    backup_flush();
#ifdef RH_HW_RENDERER
    GlGpu_Shutdown();
#endif
#ifdef RH_FRONTEND
    Frontend_Shutdown();
    Port_Shutdown();
    if (relaunch) {
        const char *cfgArg = NULL;
        int i;
        for (i = 1; i + 1 < argc; i++)
            if (strcmp(argv[i], "--config") == 0) cfgArg = argv[i + 1];
        Frontend_Relaunch(cfgArg);
    }
#else
    Port_Shutdown();
#endif
    return g_exitSystem ? RT_EXIT_SYSTEM : 0;
}
