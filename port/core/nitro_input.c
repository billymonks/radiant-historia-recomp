/* PAD_ and TP_ shims: report what the port runtime sampled at the last V-blank. */
#include "nitro/pad.h"
#include "nitro/tp.h"

#include "port/input.h"
#include "port/port.h"

typedef char PadBitsMatch[(PAD_BUTTON_A == PORT_KEY_A && PAD_KEY_DOWN == PORT_KEY_DOWN &&
                           PAD_BUTTON_L == PORT_KEY_L && PAD_BUTTON_Y == PORT_KEY_Y &&
                           PAD_BUTTON_DEBUG == PORT_KEY_DEBUG)
                              ? 1
                              : -1];

u16 PAD_Read(void) {
    return (u16)(Port_GetHostInput()->keys & PAD_ALL_MASK);
}

BOOL PAD_DetectFold(void) {
    return Port_GetHostInput()->lidClosed;
}

/* ---- Touch panel ---- */

void TP_Init(void) {
}

BOOL TP_GetUserInfo(TPCalibrateParam *param) {
    param->x0 = 0;
    param->y0 = 0;
    param->xDotSize = 1 << 12;
    param->yDotSize = 1 << 12;
    return TRUE;
}

void TP_SetCalibrateParam(const TPCalibrateParam *param) {
    (void)param;
}

u32 TP_RequestRawSampling(TPData *data) {
    const PortTouch *t = Port_GetTouch();
    data->touch = t->down ? TP_TOUCH_ON : TP_TOUCH_OFF;
    data->validity = TP_VALIDITY_VALID;
    data->x = (u16)(t->down ? t->x : 0);
    data->y = (u16)(t->down ? t->y : 0);
    return TP_RESULT_SUCCESS;
}

void TP_RequestSamplingAsync(void) {
}

u32 TP_WaitRawResult(TPData *data) {
    return TP_RequestRawSampling(data);
}

void TP_GetCalibratedPoint(TPData *disp, const TPData *raw) {
    *disp = *raw;
}
