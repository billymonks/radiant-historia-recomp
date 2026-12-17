/* Byte-order helpers. Read through these, since unaligned loads fault on the SH-4. */
#ifndef RH_AUDIO_BYTES_H
#define RH_AUDIO_BYTES_H

#include <stdint.h>

#if defined(_MSC_VER)
#define RH_INLINE static __inline
#else
#define RH_INLINE static inline
#endif

RH_INLINE uint16_t rh_rd16le(const uint8_t *p)
{
    return (uint16_t)(p[0] | (p[1] << 8));
}

RH_INLINE uint32_t rh_rd24le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16);
}

RH_INLINE uint32_t rh_rd32le(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

RH_INLINE uint16_t rh_rd16be(const uint8_t *p)
{
    return (uint16_t)((p[0] << 8) | p[1]);
}

RH_INLINE uint32_t rh_rd32be(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) |
           (uint32_t)p[3];
}

RH_INLINE void rh_wr16le(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
}

RH_INLINE void rh_wr32le(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

#endif
