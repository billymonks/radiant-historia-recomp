#include "port/compositor.h"

#include <string.h>

void Compositor_Init(Compositor *c) {
    memset(c, 0, sizeof(*c));
    c->layout = COMPOSITOR_LAYOUT_STACKED;
    c->mainScreen = PORT_SCREEN_TOP;
    c->overlayVisible = TRUE;
    c->overlayCorner = COMPOSITOR_CORNER_BOTTOM_RIGHT;
    c->overlayPercent = 30;
    c->overlayAlpha = 224;
    c->integerScale = FALSE;
    c->gap = 0;
}

/* Size of the layout's content in DS pixels. */
static void ContentSize(const Compositor *c, int *w, int *h) {
    switch (c->layout) {
    case COMPOSITOR_LAYOUT_SIDE_BY_SIDE:
        *w = PORT_SCREEN_W * 2 + c->gap;
        *h = PORT_SCREEN_H;
        break;
    case COMPOSITOR_LAYOUT_SINGLE:
        *w = PORT_SCREEN_W;
        *h = PORT_SCREEN_H;
        break;
    case COMPOSITOR_LAYOUT_TV:
        *w = 2 * (c->tvWidth > 0 ? c->tvWidth : 320);
        *h = 480;
        break;
    case COMPOSITOR_LAYOUT_STACKED:
    default:
        *w = PORT_SCREEN_W;
        *h = PORT_SCREEN_H * 2 + c->gap;
        break;
    }
}

/* Fits a cw x ch box into outW x outH, keeping the aspect ratio, centred. */
static CompositorRect FitBox(const Compositor *c, int cw, int ch, int outW, int outH) {
    CompositorRect r;
    /* Whole multiples of the picture. The tv box is counted in half pixels (480 units for 240
     * lines), so its unit is 2. A window smaller than the picture is fitted instead of cut off. */
    int unit = c->layout == COMPOSITOR_LAYOUT_TV ? 2 : 1;
    int sx = outW / (cw / unit), sy = outH / (ch / unit);
    int s = sx < sy ? sx : sy;
    if (c->integerScale && s >= 1) {
        r.w = cw / unit * s;
        r.h = ch / unit * s;
    } else if ((long long)outW * ch <= (long long)outH * cw) {
        r.w = outW;
        r.h = (int)((long long)outW * ch / cw);
    } else {
        r.h = outH;
        r.w = (int)((long long)outH * cw / ch);
    }
    r.x = (outW - r.w) / 2;
    r.y = (outH - r.h) / 2;
    return r;
}

/* Sub-rectangle (in DS pixels within the content box) scaled into the fitted box. */
static CompositorRect Place(CompositorRect box, int cw, int ch, int x, int y, int w, int h) {
    CompositorRect r;
    int x1 = (int)((long long)(x + w) * box.w / cw);
    int y1 = (int)((long long)(y + h) * box.h / ch);
    r.x = (int)((long long)x * box.w / cw);
    r.y = (int)((long long)y * box.h / ch);
    r.w = x1 - r.x;
    r.h = y1 - r.y;
    r.x += box.x;
    r.y += box.y;
    return r;
}

static void AddView(CompositorFrame *out, PortScreen s, CompositorRect dst, u8 alpha, BOOL border) {
    CompositorView *v = &out->views[out->count++];
    v->screen = s;
    v->dst = dst;
    v->alpha = alpha;
    v->border = border;
}

void Compositor_Layout(const Compositor *c, int outW, int outH, CompositorFrame *out) {
    int cw, ch;
    CompositorRect box;

    memset(out, 0, sizeof(*out));
    out->outW = outW;
    out->outH = outH;
    if (outW <= 0 || outH <= 0) return;

    ContentSize(c, &cw, &ch);
    box = FitBox(c, cw, ch, outW, outH);

    switch (c->layout) {
    case COMPOSITOR_LAYOUT_SIDE_BY_SIDE:
        AddView(out, PORT_SCREEN_TOP, Place(box, cw, ch, 0, 0, PORT_SCREEN_W, PORT_SCREEN_H), 255, FALSE);
        AddView(out, PORT_SCREEN_BOTTOM,
                Place(box, cw, ch, PORT_SCREEN_W + c->gap, 0, PORT_SCREEN_W, PORT_SCREEN_H), 255, FALSE);
        break;

    case COMPOSITOR_LAYOUT_SINGLE: {
        PortScreen other = c->mainScreen == PORT_SCREEN_TOP ? PORT_SCREEN_BOTTOM : PORT_SCREEN_TOP;
        AddView(out, c->mainScreen, box, 255, FALSE);
        if (c->overlayVisible) {
            CompositorRect r;
            int pct = c->overlayPercent < 10 ? 10 : (c->overlayPercent > 100 ? 100 : c->overlayPercent);
            int margin = box.w / 64;
            r.w = box.w * pct / 100;
            r.h = r.w * PORT_SCREEN_H / PORT_SCREEN_W;
            r.x = (c->overlayCorner == COMPOSITOR_CORNER_TOP_LEFT ||
                   c->overlayCorner == COMPOSITOR_CORNER_BOTTOM_LEFT)
                      ? box.x + margin
                      : box.x + box.w - r.w - margin;
            r.y = (c->overlayCorner == COMPOSITOR_CORNER_TOP_LEFT ||
                   c->overlayCorner == COMPOSITOR_CORNER_TOP_RIGHT)
                      ? box.y + margin
                      : box.y + box.h - r.h - margin;
            AddView(out, other, r, c->overlayAlpha, TRUE);
        }
        break;
    }

    case COMPOSITOR_LAYOUT_TV:
        if (c->tvScreen) {
            /* The frame, centred, at two output units per tv pixel. A 4:3 frame in a wider box has
             * black at its sides. */
            int fw = 2 * (c->tvFrameW > 0 ? c->tvFrameW : 320);
            AddView(out, PORT_SCREEN_TV, fw == cw ? box : Place(box, cw, ch, (cw - fw) / 2, 0, fw, ch), 255, FALSE);
        } else if (c->tvBlank) {
            /* The game has not drawn a tv screen since it started: show black. */
        } else {
            /* A screen without a tv version: both DS screens, each 320x240 units, stacked in the
             * middle. */
            AddView(out, PORT_SCREEN_TOP, Place(box, cw, ch, cw / 2 - 160, 0, 320, 240), 255, FALSE);
            AddView(out, PORT_SCREEN_BOTTOM, Place(box, cw, ch, cw / 2 - 160, 240, 320, 240), 255, FALSE);
        }
        break;

    case COMPOSITOR_LAYOUT_STACKED:
    default:
        AddView(out, PORT_SCREEN_TOP, Place(box, cw, ch, 0, 0, PORT_SCREEN_W, PORT_SCREEN_H), 255, FALSE);
        AddView(out, PORT_SCREEN_BOTTOM,
                Place(box, cw, ch, 0, PORT_SCREEN_H + c->gap, PORT_SCREEN_W, PORT_SCREEN_H), 255, FALSE);
        break;
    }
}

BOOL Compositor_OutputToScreen(const CompositorFrame *frame, int x, int y, PortScreen *screen,
                               int *sx, int *sy) {
    int i;
    for (i = frame->count - 1; i >= 0; i--) {
        const CompositorView *v = &frame->views[i];
        const CompositorRect *r = &v->dst;
        if (r->w <= 0 || r->h <= 0) continue;
        if (x >= r->x && x < r->x + r->w && y >= r->y && y < r->y + r->h) {
            *screen = v->screen;
            *sx = (int)((long long)(x - r->x) * PORT_SCREEN_W / r->w);
            *sy = (int)((long long)(y - r->y) * PORT_SCREEN_H / r->h);
            return TRUE;
        }
    }
    return FALSE;
}

void Compositor_PreferredSize(const Compositor *c, int scale, int *w, int *h) {
    int cw, ch;
    if (scale < 1) scale = 1;
    ContentSize(c, &cw, &ch);
    if (c->layout == COMPOSITOR_LAYOUT_TV) scale = scale > 2 ? scale : 2; /* 640x480 at scale 2 */
    *w = cw * scale / (c->layout == COMPOSITOR_LAYOUT_TV ? 2 : 1);
    *h = ch * scale / (c->layout == COMPOSITOR_LAYOUT_TV ? 2 : 1);
}

void Compositor_NextLayout(Compositor *c) {
    c->layout = (CompositorLayout)((c->layout + 1) % COMPOSITOR_LAYOUT_COUNT);
}

void Compositor_SwapScreens(Compositor *c) {
    c->mainScreen = c->mainScreen == PORT_SCREEN_TOP ? PORT_SCREEN_BOTTOM : PORT_SCREEN_TOP;
}

void Compositor_ToggleOverlay(Compositor *c) {
    c->overlayVisible = !c->overlayVisible;
}

const char *Compositor_LayoutName(CompositorLayout layout) {
    switch (layout) {
    case COMPOSITOR_LAYOUT_STACKED: return "stacked";
    case COMPOSITOR_LAYOUT_SIDE_BY_SIDE: return "side-by-side";
    case COMPOSITOR_LAYOUT_SINGLE: return "single";
    case COMPOSITOR_LAYOUT_TV: return "tv";
    default: return "?";
    }
}

BOOL Compositor_ParseLayout(const char *name, CompositorLayout *out) {
    if (strcmp(name, "stacked") == 0) {
        *out = COMPOSITOR_LAYOUT_STACKED;
    } else if (strcmp(name, "side") == 0 || strcmp(name, "side-by-side") == 0) {
        *out = COMPOSITOR_LAYOUT_SIDE_BY_SIDE;
    } else if (strcmp(name, "single") == 0) {
        *out = COMPOSITOR_LAYOUT_SINGLE;
    } else if (strcmp(name, "tv") == 0) {
        *out = COMPOSITOR_LAYOUT_TV;
    } else {
        return FALSE;
    }
    return TRUE;
}
