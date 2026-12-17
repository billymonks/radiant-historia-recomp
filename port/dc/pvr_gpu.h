#ifndef PORT_DC_PVR_GPU_H
#define PORT_DC_PVR_GPU_H

/* The DS 2D and 3D engines drawn by the PowerVR (pvr_gpu.c). */

#include "port/platform.h"

/* Running totals for the readout (dc_hud.c): time spent in the hand-overs, waiting for the
 * PowerVR and drawing, and the 3D polygons converted. */
typedef struct PvrGpuTotals {
    u64 ns2d, ns3d, nsWait, nsPresent;
    u32 polys3d;
    u32 same; /* frames not sent because the picture would not change */
    u32 differ[4]; /* frames sent because of: VRAM, the 3D lists, the views or readout, the 2D state */
    u32 dropped; /* pictures not sent because the frame was late */
    u32 texHeld; /* 3D hand-overs that left textures for the next (tex_ready) */
    u32 texAhead; /* textures converted before they were drawn (tex_ahead) */
} PvrGpuTotals;
extern PvrGpuTotals gPvrTotals;

/* Call after pvr_init. Sets the palette format, punch-through reference and z clip. */
void PvrGpu_Init(void);
/* Draws the views of the frame (one PowerVR scene). */
void PvrGpu_Present(const CompositorFrame *frame);
/* Converts textures ahead in the time left before the frame is due (Platform_BeforePace). */
void PvrGpu_Ahead(void);
/* What the last PvrGpu_Present did, for RH_FLIPLOG: d drawn, s same picture, h half of dual
 * 3D, H held for textures, X dropped as late. */
extern char gPvrOutcome;
/* Toggles bilinear filtering of the world's textures (both triggers + X). */
BOOL PvrGpu_ToggleFilter(void); /* returns the new state */

#endif
