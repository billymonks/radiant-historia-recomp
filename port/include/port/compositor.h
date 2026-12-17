#ifndef PORT_COMPOSITOR_H
#define PORT_COMPOSITOR_H

#include <types.h>

/* Decides where each DS screen goes in the window, at what size, and whether it is shown.
 * Integer math only, no backend. The tv layout's single screen is drawn by the game itself
 * (docs/tv_layer.md). */

#define PORT_SCREEN_W 256
#define PORT_SCREEN_H 192

typedef enum PortScreen {
    PORT_SCREEN_TOP = 0,
    PORT_SCREEN_BOTTOM = 1,
    PORT_SCREEN_COUNT = 2,
    PORT_SCREEN_TV = 2 /* the 320x240 tv screen (docs/tv_layer.md), TV layout only */
} PortScreen;

typedef enum CompositorLayout {
    COMPOSITOR_LAYOUT_STACKED = 0,  /* top above bottom, like the DS */
    COMPOSITOR_LAYOUT_SIDE_BY_SIDE, /* top left, bottom right */
    COMPOSITOR_LAYOUT_SINGLE,       /* one screen fills the view, the other is an optional inset */
    COMPOSITOR_LAYOUT_TV,           /* one screen at 640x480 (wider with tvWidth): the tv screen, or the DS screens stacked */
    COMPOSITOR_LAYOUT_COUNT
} CompositorLayout;

typedef enum CompositorCorner {
    COMPOSITOR_CORNER_TOP_LEFT = 0,
    COMPOSITOR_CORNER_TOP_RIGHT,
    COMPOSITOR_CORNER_BOTTOM_LEFT,
    COMPOSITOR_CORNER_BOTTOM_RIGHT
} CompositorCorner;

typedef struct Compositor {
    CompositorLayout layout;
    PortScreen mainScreen;          /* SINGLE: which screen fills the view */
    BOOL overlayVisible;            /* SINGLE: show the other screen as an inset */
    CompositorCorner overlayCorner; /* SINGLE: where the inset sits */
    int overlayPercent;             /* SINGLE: inset width as % of the main view width */
    u8 overlayAlpha;                /* SINGLE: 255 = opaque */
    BOOL integerScale;              /* only scale by whole multiples (sharp pixels) */
    int gap;                        /* dual layouts: gap between screens, in DS pixels */
    BOOL tvScreen;                  /* TV: the game drew this frame for the tv screen (else the DS screens show) */
    BOOL tvBlank;                   /* TV, no tv screen: nothing shown (black), not the DS screens */
    /* TV: the width in tv pixels the window is fitted to (0: 320; wider with the PC's aspect
     * setting), and the width of the frame shown (0: 320). A narrower frame (a 4:3 menu in a
     * wide setting) is shown in the middle, at the same size, with black at its sides. */
    int tvWidth, tvFrameW;
} Compositor;

typedef struct CompositorRect {
    int x, y, w, h;
} CompositorRect;

typedef struct CompositorView {
    PortScreen screen;
    CompositorRect dst; /* in output pixels */
    u8 alpha;           /* 255 = opaque */
    BOOL border;        /* draw a frame around it (insets) */
} CompositorView;

/* Result of a layout pass: views in back-to-front draw order. */
typedef struct CompositorFrame {
    int outW, outH;
    int count;
    CompositorView views[PORT_SCREEN_COUNT];
} CompositorFrame;

void Compositor_Init(Compositor *c);

void Compositor_Layout(const Compositor *c, int outW, int outH, CompositorFrame *out);

/* Maps an output pixel to a DS screen pixel, front-most view first. FALSE if there is no screen. */
BOOL Compositor_OutputToScreen(const CompositorFrame *frame, int x, int y, PortScreen *screen,
                               int *sx, int *sy);

/* Output size that shows the current layout at `scale` x DS resolution. */
void Compositor_PreferredSize(const Compositor *c, int scale, int *w, int *h);

void Compositor_NextLayout(Compositor *c);
void Compositor_SwapScreens(Compositor *c);
void Compositor_ToggleOverlay(Compositor *c);

const char *Compositor_LayoutName(CompositorLayout layout);
/* Accepts "stacked", "side", "side-by-side", "single", "tv". */
BOOL Compositor_ParseLayout(const char *name, CompositorLayout *out);

#endif /* PORT_COMPOSITOR_H */
