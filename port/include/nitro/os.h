#ifndef NITRO_OS_H
#define NITRO_OS_H

/* NitroSDK OS_ subset for rh_demo's frame loop (port/core/nitro_os.c). */

#include <types.h>

/* ---- Interrupts ---- */

typedef u32 OSIrqMask;
typedef void (*OSIrqFunction)(void);

#define OS_IE_V_BLANK (1UL << 0)
#define OS_IE_H_BLANK (1UL << 1)
#define OS_IE_V_COUNT (1UL << 2)
#define OS_IE_TIMER0 (1UL << 3)
#define OS_IE_TIMER1 (1UL << 4)
#define OS_IE_TIMER2 (1UL << 5)
#define OS_IE_TIMER3 (1UL << 6)

/* Saved CPSR interrupt bits on hardware; any value round-trips through the host shim. */
typedef u32 OSIntrMode;

OSIntrMode OS_DisableInterrupts(void);
OSIntrMode OS_EnableInterrupts(void);
OSIntrMode OS_RestoreInterrupts(OSIntrMode state);

BOOL OS_EnableIrq(void);
BOOL OS_DisableIrq(void);
BOOL OS_RestoreIrq(BOOL enable);

OSIrqMask OS_SetIrqMask(OSIrqMask mask);
OSIrqMask OS_GetIrqMask(void);
OSIrqMask OS_EnableIrqMask(OSIrqMask mask);
OSIrqMask OS_DisableIrqMask(OSIrqMask mask);

void OS_SetIrqFunction(OSIrqMask mask, OSIrqFunction function);
OSIrqFunction OS_GetIrqFunction(OSIrqMask mask);
void OS_SetIrqCheckFlag(OSIrqMask mask);

/* Blocks until the next V-blank. On the port this is where a frame ends. */
void OS_WaitVBlankIntr(void);

/* ---- Init / tick ---- */

#define OS_SYSTEM_CLOCK 33513982UL /* ARM9 bus clock, Hz */

typedef u64 OSTick;

void OS_Init(void);
void OS_InitTick(void);
BOOL OS_IsTickAvailable(void);
OSTick OS_GetTick(void);

/* One tick = 64 system clocks. */
#define OS_TicksToMicroSeconds(tick) (((u64)(tick) * 64ULL * 1000000ULL) / OS_SYSTEM_CLOCK)
#define OS_TicksToMilliSeconds(tick) (((u64)(tick) * 64ULL * 1000ULL) / OS_SYSTEM_CLOCK)
#define OS_MicroSecondsToTicks(us) (((u64)(us) * OS_SYSTEM_CLOCK) / (64ULL * 1000000ULL))
#define OS_MilliSecondsToTicks(ms) (((u64)(ms) * OS_SYSTEM_CLOCK) / (64ULL * 1000ULL))

/* ---- Debug output / termination ---- */

void OS_Printf(const char *fmt, ...);
void OS_Panic(const char *fmt, ...);
void OS_Terminate(void);

#endif /* NITRO_OS_H */
