/*
 * Dreamcast entry point: finds the ROM, builds a command line and runs port/rt/main.c (rh_main).
 *
 * A disc can have rhdc_args.txt in its root (make RHDC_ARGS=...) with more options. NAME=VALUE
 * words set environment variables:
 *   RH_SCENE=N     start from /cd/sceneN.state
 *   RH_HUD=1       show the readout (dc_hud.c)
 *   RH_TESTCARD=1  show the PowerVR test card
 *
 * Both triggers at boot open the boot menu (dc_menu.c), unless the disc has that file.
 */
#include <kos.h>
#include <malloc.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "dc_testcard.h"
#include "dc_menu.h"
#include "dc_vmu.h"

KOS_INIT_FLAGS(INIT_DEFAULT);

int rh_main(int argc, char **argv);
void boot_rom_stop(void); /* port/rt/boot.c */
#define RH_EXIT_SYSTEM 3 /* rh_main's return value for leaving to the system (RT_EXIT_SYSTEM, port/rt/main.c) */
void rt_mmu_init(void);

static const char *const kRomPaths[] = { "/cd/baserom.nds", "/pc/baserom.nds", "/sd/baserom.nds" };

#define MAX_ARGS 64

static int add_args_file(const char *path, char **argv, int argc)
{
    static char text[4096];
    FILE *f = fopen(path, "r");
    size_t n;
    char *p;
    if (!f) return argc;
    n = fread(text, 1, sizeof text - 1, f);
    fclose(f);
    text[n] = 0;
    for (p = strtok(text, " \t\r\n"); p && argc < MAX_ARGS - 1; p = strtok(NULL, " \t\r\n")) {
        char *eq = strchr(p, '=');
        if (p[0] != '-' && eq) {
            *eq = 0;
            setenv(p, eq + 1, 1);
            printf("[rhdc] %s=%s\n", p, eq + 1);
        } else {
            argv[argc++] = p;
        }
    }
    return argc;
}

/* TRUE if both triggers of the first controller are held, which shows the boot menu. */
static BOOL boot_triggers(void)
{
    maple_device_t *dev = maple_enum_type(0, MAPLE_FUNC_CONTROLLER);
    cont_state_t *st = dev ? (cont_state_t *)maple_dev_status(dev) : NULL;
    return st && st->ltrig > 128 && st->rtrig > 128;
}

int main(int argc0, char **argv0)
{
    static char *argv[MAX_ARGS];
    static char scenePath[32];
    const char *rom = NULL;
    BOOL scripted, quiet = FALSE, lowres;
    int argc = 0, i;
    (void)argc0;
    (void)argv0;

    printf("[rhdc] Radiant Historia, Dreamcast runtime\n");
#ifdef RT_MMU
    rt_mmu_init(); /* maps main RAM, before anything touches it */
#endif
    for (i = 0; i < (int)(sizeof kRomPaths / sizeof kRomPaths[0]); i++) {
        FILE *f = fopen(kRomPaths[i], "rb");
        if (f) {
            fclose(f);
            rom = kRomPaths[i];
            break;
        }
    }
    if (!rom) {
        printf("[rhdc] no cartridge image (baserom.nds) on the disc\n");
        return 1;
    }
    printf("[rhdc] cartridge image: %s\n", rom);

    /* The game's threads run on fibers with their own stacks (port/rt/cpu.c), which KOS would
     * report as a stack overrun. It skips that check when the stack size is 0. */
    thd_get_current()->stack_size = 0;
    DcVmu_Init(rom); /* the save and settings on the memory card */
    setenv("RH_3D_THREADS", "1", 1);
    argv[argc++] = "rh_dc";
    argv[argc++] = "--rom";
    argv[argc++] = (char *)rom;
    argv[argc++] = "--save";
    argv[argc++] = ""; /* no save file: dc_vmu.c provides the chip's image */
    argv[argc++] = "--layout";
    argv[argc++] = "tv";
    {
        FILE *f = fopen("/cd/rhdc_args.txt", "r");
        scripted = f != NULL;
        quiet = f == NULL;
        if (f) fclose(f);
    }
    argc = add_args_file("/cd/rhdc_args.txt", argv, argc);
    if (getenv("RH_MENU_KEYS")) scripted = FALSE; /* the menu, driven by a script */
    lowres = getenv("RH_240P") && atoi(getenv("RH_240P")); /* the boot menu can change it */
    if (getenv("RH_TESTCARD")) DcTestCard_Run();
#ifdef DC_BOOT_MENU
    /* A script's presses (RH_MENU_KEYS) show the menu too. */
    if (!scripted && (getenv("RH_MENU_KEYS") || boot_triggers())) DcMenu_Run(&lowres);
#else
    (void)scripted;
#endif
    i = getenv("RH_SCENE") ? atoi(getenv("RH_SCENE")) : 0;
    if (lowres) {
        /* 320x240, the tv layout's own size, 240p on a television */
        DcVideo_Set240p();
    } else if (argc < MAX_ARGS - 1) {
        /* Projects the 3D at 640x480 as well (hw_tv_scale 2), so vertices have the output's
         * precision. */
        argv[argc++] = "--hires";
    }
    if (i >= 1 && i <= 99 && argc < MAX_ARGS - 2) {
        FILE *f;
        snprintf(scenePath, sizeof scenePath, "/cd/scene%d.state", i);
        f = fopen(scenePath, "rb");
        if (f) {
            fclose(f);
            argv[argc++] = "--load-state";
            argv[argc++] = scenePath;
            printf("[rhdc] starting from %s\n", scenePath);
        } else {
            printf("[rhdc] no %s on the disc\n", scenePath);
        }
    }
    argv[argc] = NULL;
    {
        struct mallinfo mi = mallinfo();
        printf("[rhdc] heap in use %d KB\n", mi.uordblks / 1024);
    }
    if (quiet) {
        /* No rhdc_args.txt: nobody reads the serial port. Turn it off, because at 115,200 baud a
         * status line can hold the game for tens of milliseconds. */
        printf("[rhdc] no rhdc_args.txt: the serial console is off from here\n");
        dbgio_disable();
    }
    if (rh_main(argc, argv) == RH_EXIT_SYSTEM) {
        /* The reset chord at the title (port/rt/main.c). Port_Shutdown has stopped the
         * sound. The BIOS hangs if a disc read is still in progress, so finish it, and
         * write the save before leaving to the menu. */
        boot_rom_stop();
        DcVmu_Flush();
        arch_menu();
    }
    return 0;
}
