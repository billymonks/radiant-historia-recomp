#ifndef PORT_DC_DC_SAMPLE_H
#define PORT_DC_DC_SAMPLE_H

/* RH_SAMPLE=FIRST,COUNT: a sampling profiler (dc_sample.c). */
void DcSample_Init(void);
void DcSample_Frame(void); /* once a presented frame */

#endif
