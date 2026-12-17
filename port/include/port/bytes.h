#ifndef PORT_BYTES_H
#define PORT_BYTES_H

#include <types.h>

/* Little-endian reads a byte at a time. Game data is often unaligned and the SH-4 faults on
 * that, so never cast a byte pointer to a wider type. */

static inline u16 Port_ReadLE16(const u8 *p) {
    return (u16)(p[0] | (p[1] << 8));
}

static inline u32 Port_ReadLE32(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

#endif /* PORT_BYTES_H */
