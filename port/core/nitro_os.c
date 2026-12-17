#include "nitro/os.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

#include "port/platform.h"
#include "port/port.h"
#include "port_internal.h"

#define IRQ_SLOTS 7 /* V-blank, H-blank, V-count, timers 0-3 */

static struct {
    BOOL irqMaster; /* REG_IME */
    OSIrqMask irqMask; /* REG_IE */
    OSIntrMode intrMode;
    OSIrqFunction handlers[IRQ_SLOTS];
    OSIrqMask checkFlags;
    BOOL tickRunning;
    u64 tickStartNs;
} sOs;

static int SlotOf(OSIrqMask mask) {
    int i;
    for (i = 0; i < IRQ_SLOTS; i++) {
        if (mask & (1UL << i)) return i;
    }
    return -1;
}

void OS_Init(void) {
    OS_InitTick();
}

/* ---- Interrupts ---- */

OSIntrMode OS_DisableInterrupts(void) {
    OSIntrMode prev = sOs.intrMode;
    sOs.intrMode = 1;
    return prev;
}

OSIntrMode OS_EnableInterrupts(void) {
    OSIntrMode prev = sOs.intrMode;
    sOs.intrMode = 0;
    return prev;
}

OSIntrMode OS_RestoreInterrupts(OSIntrMode state) {
    OSIntrMode prev = sOs.intrMode;
    sOs.intrMode = state;
    return prev;
}

BOOL OS_EnableIrq(void) {
    BOOL prev = sOs.irqMaster;
    sOs.irqMaster = TRUE;
    return prev;
}

BOOL OS_DisableIrq(void) {
    BOOL prev = sOs.irqMaster;
    sOs.irqMaster = FALSE;
    return prev;
}

BOOL OS_RestoreIrq(BOOL enable) {
    BOOL prev = sOs.irqMaster;
    sOs.irqMaster = enable;
    return prev;
}

OSIrqMask OS_SetIrqMask(OSIrqMask mask) {
    OSIrqMask prev = sOs.irqMask;
    sOs.irqMask = mask;
    return prev;
}

OSIrqMask OS_GetIrqMask(void) {
    return sOs.irqMask;
}

OSIrqMask OS_EnableIrqMask(OSIrqMask mask) {
    OSIrqMask prev = sOs.irqMask;
    sOs.irqMask |= mask;
    return prev;
}

OSIrqMask OS_DisableIrqMask(OSIrqMask mask) {
    OSIrqMask prev = sOs.irqMask;
    sOs.irqMask &= ~mask;
    return prev;
}

void OS_SetIrqFunction(OSIrqMask mask, OSIrqFunction function) {
    int i;
    for (i = 0; i < IRQ_SLOTS; i++) {
        if (mask & (1UL << i)) sOs.handlers[i] = function;
    }
}

OSIrqFunction OS_GetIrqFunction(OSIrqMask mask) {
    int slot = SlotOf(mask);
    return slot >= 0 ? sOs.handlers[slot] : NULL;
}

void OS_SetIrqCheckFlag(OSIrqMask mask) {
    sOs.checkFlags |= mask;
}

void OS_WaitVBlankIntr(void) {
    Port_VBlank();
}

void NitroOs_DispatchVBlank(void) {
    if (sOs.irqMaster && (sOs.irqMask & OS_IE_V_BLANK) && sOs.handlers[0] != NULL) {
        sOs.handlers[0]();
    }
}

/* ---- Tick ---- */

void OS_InitTick(void) {
    if (!sOs.tickRunning) {
        sOs.tickStartNs = Platform_TicksNs();
        sOs.tickRunning = TRUE;
    }
}

BOOL OS_IsTickAvailable(void) {
    return sOs.tickRunning;
}

OSTick OS_GetTick(void) {
    u64 ns, sec, rem;
    if (!sOs.tickRunning) return 0;
    ns = Platform_TicksNs() - sOs.tickStartNs;
    sec = ns / 1000000000ULL;
    rem = ns % 1000000000ULL;
    /* ticks = ns * (OS_SYSTEM_CLOCK / 64) / 1e9, split to avoid overflow */
    return sec * OS_SYSTEM_CLOCK / 64 + rem * OS_SYSTEM_CLOCK / 64000000000ULL;
}

/* ---- Debug output ---- */

void OS_Printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
}

void OS_Panic(const char *fmt, ...) {
    va_list ap;
    fputs("OS_Panic: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    abort();
}

void OS_Terminate(void) {
    Port_Shutdown();
    exit(0);
}
