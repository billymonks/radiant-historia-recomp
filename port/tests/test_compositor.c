/* Layout math checks for the compositor (no window needed). */
#include <stdio.h>

#include "port/compositor.h"

static int sFailures;

#define CHECK(cond)                                                    \
    do {                                                               \
        if (!(cond)) {                                                 \
            fprintf(stderr, "%s:%d: CHECK(%s)\n", __FILE__, __LINE__, #cond); \
            sFailures++;                                               \
        }                                                              \
    } while (0)

static int RectIs(CompositorRect r, int x, int y, int w, int h) {
    return r.x == x && r.y == y && r.w == w && r.h == h;
}

static void TestStacked(void) {
    Compositor c;
    CompositorFrame f;
    PortScreen s;
    int x, y;
    Compositor_Init(&c);
    c.layout = COMPOSITOR_LAYOUT_STACKED;
    Compositor_Layout(&c, 512, 768, &f);
    CHECK(f.count == 2);
    CHECK(f.views[0].screen == PORT_SCREEN_TOP && RectIs(f.views[0].dst, 0, 0, 512, 384));
    CHECK(f.views[1].screen == PORT_SCREEN_BOTTOM && RectIs(f.views[1].dst, 0, 384, 512, 384));
    /* Mouse in the lower half maps to the bottom screen at half scale. */
    CHECK(Compositor_OutputToScreen(&f, 100, 384 + 50, &s, &x, &y));
    CHECK(s == PORT_SCREEN_BOTTOM && x == 50 && y == 25);
    /* Wider window: letterboxed and centred horizontally. */
    Compositor_Layout(&c, 1000, 768, &f);
    CHECK(RectIs(f.views[0].dst, 244, 0, 512, 384));
    CHECK(!Compositor_OutputToScreen(&f, 10, 10, &s, &x, &y));
}

static void TestSideBySide(void) {
    Compositor c;
    CompositorFrame f;
    PortScreen s;
    int x, y, w, h;
    Compositor_Init(&c);
    c.layout = COMPOSITOR_LAYOUT_SIDE_BY_SIDE;
    Compositor_PreferredSize(&c, 2, &w, &h);
    CHECK(w == 1024 && h == 384);
    Compositor_Layout(&c, 1024, 384, &f);
    CHECK(RectIs(f.views[0].dst, 0, 0, 512, 384));
    CHECK(RectIs(f.views[1].dst, 512, 0, 512, 384));
    CHECK(Compositor_OutputToScreen(&f, 1023, 383, &s, &x, &y));
    CHECK(s == PORT_SCREEN_BOTTOM && x == 255 && y == 191);
}

static void TestSingle(void) {
    Compositor c;
    CompositorFrame f;
    PortScreen s;
    int x, y;
    Compositor_Init(&c);
    c.layout = COMPOSITOR_LAYOUT_SINGLE;
    c.mainScreen = PORT_SCREEN_TOP;
    c.overlayVisible = TRUE;
    c.overlayPercent = 25;
    c.overlayCorner = COMPOSITOR_CORNER_BOTTOM_RIGHT;
    Compositor_Layout(&c, 640, 480, &f);
    CHECK(f.count == 2);
    CHECK(f.views[0].screen == PORT_SCREEN_TOP && RectIs(f.views[0].dst, 0, 0, 640, 480));
    CHECK(f.views[1].screen == PORT_SCREEN_BOTTOM && f.views[1].border);
    CHECK(RectIs(f.views[1].dst, 640 - 160 - 10, 480 - 120 - 10, 160, 120));
    /* The inset is in front, so clicks on it hit the bottom screen. */
    CHECK(Compositor_OutputToScreen(&f, 470 + 80, 350 + 60, &s, &x, &y));
    CHECK(s == PORT_SCREEN_BOTTOM && x == 128 && y == 96);
    CHECK(Compositor_OutputToScreen(&f, 10, 10, &s, &x, &y) && s == PORT_SCREEN_TOP);

    Compositor_ToggleOverlay(&c);
    Compositor_Layout(&c, 640, 480, &f);
    CHECK(f.count == 1);

    Compositor_SwapScreens(&c);
    Compositor_Layout(&c, 640, 480, &f);
    CHECK(f.count == 1 && f.views[0].screen == PORT_SCREEN_BOTTOM);
}

static void TestIntegerScaleAndCycle(void) {
    Compositor c;
    CompositorFrame f;
    CompositorLayout l;
    Compositor_Init(&c);
    c.layout = COMPOSITOR_LAYOUT_SINGLE;
    c.overlayVisible = FALSE;
    c.integerScale = TRUE;
    Compositor_Layout(&c, 640, 480, &f);
    CHECK(RectIs(f.views[0].dst, 64, 48, 512, 384));

    c.layout = COMPOSITOR_LAYOUT_STACKED;
    Compositor_NextLayout(&c);
    CHECK(c.layout == COMPOSITOR_LAYOUT_SIDE_BY_SIDE);
    Compositor_NextLayout(&c);
    CHECK(c.layout == COMPOSITOR_LAYOUT_SINGLE);
    Compositor_NextLayout(&c);
    CHECK(c.layout == COMPOSITOR_LAYOUT_TV);
    Compositor_NextLayout(&c);
    CHECK(c.layout == COMPOSITOR_LAYOUT_STACKED);
    CHECK(Compositor_ParseLayout("tv", &l) && l == COMPOSITOR_LAYOUT_TV);
    CHECK(Compositor_ParseLayout("side", &l) && l == COMPOSITOR_LAYOUT_SIDE_BY_SIDE);
    CHECK(!Compositor_ParseLayout("diagonal", &l));
}

static void TestTv(void) {
    Compositor c;
    CompositorFrame f;
    int w, h;
    Compositor_Init(&c);
    c.layout = COMPOSITOR_LAYOUT_TV;
    Compositor_PreferredSize(&c, 2, &w, &h);
    CHECK(w == 640 && h == 480);
    /* a frame the game drew for the tv screen fills the 4:3 view */
    c.tvScreen = TRUE;
    Compositor_Layout(&c, 1280, 960, &f);
    CHECK(f.count == 1 && f.views[0].screen == PORT_SCREEN_TV && RectIs(f.views[0].dst, 0, 0, 1280, 960));
    /* any other frame: the DS screens stacked in the middle, each 320x240 at 640x480 */
    c.tvScreen = FALSE;
    Compositor_Layout(&c, 640, 480, &f);
    CHECK(f.count == 2 && f.views[0].screen == PORT_SCREEN_TOP && RectIs(f.views[0].dst, 160, 0, 320, 240));
    CHECK(f.views[1].screen == PORT_SCREEN_BOTTOM && RectIs(f.views[1].dst, 160, 240, 320, 240));
}

int main(void) {
    TestStacked();
    TestSideBySide();
    TestSingle();
    TestIntegerScaleAndCycle();
    TestTv();
    if (sFailures == 0) printf("compositor: all checks passed\n");
    return sFailures != 0;
}
