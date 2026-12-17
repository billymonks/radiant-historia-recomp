#ifndef TYPES_H
#define TYPES_H

typedef unsigned char u8;
typedef unsigned short u16;
typedef unsigned int u32;
typedef unsigned long long u64;
typedef signed char s8;
typedef signed short s16;
typedef signed int s32;
typedef signed long long s64;

typedef volatile u8 vu8;
typedef volatile u16 vu16;
typedef volatile u32 vu32;

typedef s32 fx32; /* 20.12 fixed point */
typedef s16 fx16; /* 4.12 fixed point */

typedef int BOOL;
#define TRUE 1
#define FALSE 0

#ifndef NULL
#define NULL ((void *)0)
#endif

#endif /* TYPES_H */
