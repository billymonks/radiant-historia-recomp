/*
 * Demo of the platform layer, without any game code: loads graphics from Data.bin and shows them.
 *
 *   top screen     a field background (scroll with the D-pad)
 *   bottom screen  a background, a button panel and a touch cursor
 *
 *   rh_demo --data <ROM file root> [options]       (--help for the list)
 *   rh_demo --data ... --selftest DIR              save a BMP of every layout to DIR
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "g2d_decode.h"
#include "nitro.h"
#include "port/databin.h"
#include "port/log.h"
#include "port/path.h"
#include "port/platform.h"
#include "port/port.h"

#define RGB15(r, g, b) ((u16)((r) | ((g) << 5) | ((b) << 10)))

typedef struct DemoImage {
    const char *nclr, *ncgr, *nscr;
    u8 *files[3];
    u32 sizes[3];
    DemoBg bg;
    BOOL ok;
} DemoImage;

static DemoImage sTop = {"Chr2D/world/ColorPalette/field_info01.NCLR",
                         "Chr2D/world/Character/field_info_bg.NCGR",
                         "Chr2D/world/Screen/field_info_bg.NSCR"};
static DemoImage sBottom = {"Chr2D/Field/subscr/ColorPalette/bg_01.NCLR",
                            "Chr2D/Field/subscr/Character/bg_01.NCGR",
                            "Chr2D/Field/subscr/Screen/bg_01.NSCR"};

static volatile u32 sVBlankCount;

static void VBlankIntr(void) {
    sVBlankCount++;
}

static BOOL LoadImage(DemoImage *img) {
    const char *names[3];
    int i;
    names[0] = img->nclr;
    names[1] = img->ncgr;
    names[2] = img->nscr;
    for (i = 0; i < 3; i++) {
        img->files[i] = (u8 *)PortDataBin_LoadFile(names[i], &img->sizes[i]);
        if (img->files[i] == NULL) {
            Port_Log("demo: %s not found in Data.bin\n", names[i]);
            return FALSE;
        }
    }
    img->ok = DemoBg_Parse(&img->bg, img->files[0], img->sizes[0], img->files[1], img->sizes[1],
                           img->files[2], img->sizes[2]);
    if (!img->ok) Port_Log("demo: could not decode %s\n", img->nscr);
    return img->ok;
}

static void FreeImage(DemoImage *img) {
    int i;
    for (i = 0; i < 3; i++) free(img->files[i]);
}

static void FillRect(u16 *fb, int x, int y, int w, int h, u16 c) {
    int i, j;
    for (j = y; j < y + h; j++) {
        if (j < 0 || j >= PORT_SCREEN_H) continue;
        for (i = x; i < x + w; i++) {
            if (i >= 0 && i < PORT_SCREEN_W) fb[j * PORT_SCREEN_W + i] = c;
        }
    }
}

/* Fallback when no data is mounted: a gradient so the compositor can still be checked. */
static void DrawTestPattern(u16 *fb, int which) {
    int x, y;
    for (y = 0; y < PORT_SCREEN_H; y++) {
        for (x = 0; x < PORT_SCREEN_W; x++) {
            int r = x >> 3, g = y * 31 / (PORT_SCREEN_H - 1), b = which ? 31 : 8;
            fb[y * PORT_SCREEN_W + x] = ((x ^ y) & 16) ? RGB15(r, g, b) : RGB15(b, r / 2, g);
        }
    }
}

/* One small box per DS button along the bottom edge; lit while held. */
static void DrawButtonPanel(u16 *fb, u16 keys) {
    static const u16 order[] = {PAD_KEY_LEFT, PAD_KEY_UP, PAD_KEY_DOWN, PAD_KEY_RIGHT,
                                PAD_BUTTON_Y, PAD_BUTTON_X, PAD_BUTTON_B, PAD_BUTTON_A,
                                PAD_BUTTON_L, PAD_BUTTON_R, PAD_BUTTON_SELECT, PAD_BUTTON_START};
    int i, n = (int)(sizeof(order) / sizeof(order[0]));
    for (i = 0; i < n; i++) {
        int x = 8 + i * 20, y = PORT_SCREEN_H - 16;
        FillRect(fb, x - 1, y - 1, 16, 10, RGB15(0, 0, 0));
        FillRect(fb, x, y, 14, 8, (keys & order[i]) ? RGB15(31, 28, 4) : RGB15(6, 6, 9));
    }
}

static void DrawCursor(u16 *fb, int x, int y) {
    FillRect(fb, x - 6, y, 13, 1, RGB15(31, 31, 31));
    FillRect(fb, x, y - 6, 1, 13, RGB15(31, 31, 31));
    FillRect(fb, x - 1, y - 1, 3, 3, RGB15(31, 0, 0));
}

/* --selftest: walk through the layouts and save one screenshot of each. */
typedef struct SelfTestStep {
    CompositorLayout layout;
    PortScreen main;
    BOOL overlay;
    const char *name;
} SelfTestStep;

static const SelfTestStep sSteps[] = {
    {COMPOSITOR_LAYOUT_STACKED, PORT_SCREEN_TOP, TRUE, "stacked"},
    {COMPOSITOR_LAYOUT_SIDE_BY_SIDE, PORT_SCREEN_TOP, TRUE, "side_by_side"},
    {COMPOSITOR_LAYOUT_SINGLE, PORT_SCREEN_TOP, TRUE, "single_top_inset"},
    {COMPOSITOR_LAYOUT_SINGLE, PORT_SCREEN_TOP, FALSE, "single_top"},
    {COMPOSITOR_LAYOUT_SINGLE, PORT_SCREEN_BOTTOM, TRUE, "single_bottom_inset"},
};
#define SELFTEST_FRAMES_PER_STEP 20

static void SelfTestFrame(const char *dir, u64 frame) {
    u64 step = frame / SELFTEST_FRAMES_PER_STEP, sub = frame % SELFTEST_FRAMES_PER_STEP;
    if (step >= sizeof(sSteps) / sizeof(sSteps[0])) {
        Port_RequestQuit();
        return;
    }
    if (sub == 0) {
        Compositor *c = Port_GetCompositor();
        c->layout = sSteps[step].layout;
        c->mainScreen = sSteps[step].main;
        c->overlayVisible = sSteps[step].overlay;
        Port_ApplyLayout();
    } else if (sub == SELFTEST_FRAMES_PER_STEP - 1) {
        char name[64], path[PORT_PATH_MAX];
        snprintf(name, sizeof(name), "layout_%d_%s.bmp", (int)step, sSteps[step].name);
        Port_JoinPath(path, sizeof(path), dir, name);
        Platform_RequestScreenshot(path);
    }
}

int main(int argc, char **argv) {
    PortConfig cfg;
    const char *selftestDir = NULL;
    int i, scrollY = 0;
    BOOL haveTop, haveBottom;
    u16 topBase[PORT_SCREEN_W * PORT_SCREEN_H], bottomBase[PORT_SCREEN_W * PORT_SCREEN_H];

    for (i = 1; i + 1 < argc; i++) {
        if (strcmp(argv[i], "--selftest") == 0) selftestDir = argv[i + 1];
    }

    Port_DefaultConfig(&cfg);
    if (!Port_ParseConfig(&cfg, argc, argv)) {
        fprintf(stderr, "  --selftest DIR    save a screenshot of every layout to DIR, then quit\n");
        return 0;
    }
    if (!Port_Init(&cfg)) return 1;

    OS_SetIrqFunction(OS_IE_V_BLANK, VBlankIntr);
    OS_EnableIrqMask(OS_IE_V_BLANK);
    OS_EnableIrq();
    TP_Init();

    haveTop = PortDataBin_IsOpen() && LoadImage(&sTop);
    haveBottom = PortDataBin_IsOpen() && LoadImage(&sBottom);
    if (!haveTop) DrawTestPattern(topBase, 0);
    if (haveBottom) {
        DemoBg_Draw(&sBottom.bg, bottomBase, 0, 0);
    } else {
        DrawTestPattern(bottomBase, 1);
    }
    Port_Log("demo: top %s, bottom %s. F1 layout, F2 inset, F3 swap, Esc quit.\n",
             haveTop ? "from Data.bin" : "test pattern", haveBottom ? "from Data.bin" : "test pattern");

    while (Port_IsRunning()) {
        u16 *top = Port_GetFramebuffer(PORT_SCREEN_TOP);
        u16 *bottom = Port_GetFramebuffer(PORT_SCREEN_BOTTOM);
        u16 keys = PAD_Read();
        TPData raw, tp;

        /* Top: the decoded background; the D-pad scrolls it vertically. */
        if (haveTop) {
            int maxScroll = sTop.bg.mapTilesH * 8 - PORT_SCREEN_H;
            if (keys & PAD_KEY_DOWN) scrollY += 2;
            if (keys & PAD_KEY_UP) scrollY -= 2;
            if (scrollY < 0) scrollY = 0;
            if (scrollY > maxScroll) scrollY = maxScroll < 0 ? 0 : maxScroll;
            DemoBg_Draw(&sTop.bg, top, 0, scrollY);
        } else {
            memcpy(top, topBase, sizeof(topBase));
        }

        /* Bottom: background, button panel, touch cursor. */
        memcpy(bottom, bottomBase, sizeof(bottomBase));
        DrawButtonPanel(bottom, keys);
        TP_RequestRawSampling(&raw);
        TP_GetCalibratedPoint(&tp, &raw);
        if (tp.touch == TP_TOUCH_ON) DrawCursor(bottom, tp.x, tp.y);

        if (selftestDir != NULL) SelfTestFrame(selftestDir, Port_GetFrameCount());

        OS_WaitVBlankIntr();
    }

    Port_Log("demo: %u frames, %u V-blank interrupts\n", (unsigned)Port_GetFrameCount(),
             (unsigned)sVBlankCount);
    FreeImage(&sTop);
    FreeImage(&sBottom);
    Port_Shutdown();
    return 0;
}
