#ifndef NITRO_TP_H
#define NITRO_TP_H

/* NitroSDK TP_ (touch panel) subset. Samples are already in screen pixels, so calibration does
 * nothing. */

#include <types.h>

#define TP_TOUCH_OFF 0
#define TP_TOUCH_ON 1

#define TP_VALIDITY_VALID 0
#define TP_VALIDITY_INVALID_X 1
#define TP_VALIDITY_INVALID_Y 2
#define TP_VALIDITY_INVALID_XY 3

#define TP_RESULT_SUCCESS 0

typedef struct TPData {
    u16 x;
    u16 y;
    u16 touch;    /* TP_TOUCH_* */
    u16 validity; /* TP_VALIDITY_* */
} TPData;

typedef struct TPCalibrateParam {
    s16 x0, y0;
    fx16 xDotSize, yDotSize;
} TPCalibrateParam;

void TP_Init(void);
BOOL TP_GetUserInfo(TPCalibrateParam *param);
void TP_SetCalibrateParam(const TPCalibrateParam *param);

/* Synchronous sample. Returns TP_RESULT_SUCCESS. */
u32 TP_RequestRawSampling(TPData *data);
void TP_RequestSamplingAsync(void);
u32 TP_WaitRawResult(TPData *data);
void TP_GetCalibratedPoint(TPData *disp, const TPData *raw);

#endif /* NITRO_TP_H */
