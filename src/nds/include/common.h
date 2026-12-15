#ifndef COMMON_H
#define COMMON_H

#include "version.h"
#include "include_asm.h"

#ifdef __NDS__
#include <stdint.h>
typedef int8_t sint8;
typedef uint8_t uint8;
typedef int16_t sint16;
typedef uint16_t uint16;
typedef int32_t sint32;
typedef uint32_t uint32;
#else
typedef signed char sint8;
typedef unsigned char uint8;
typedef signed short sint16;
typedef unsigned short uint16;
typedef signed int sint32;
typedef unsigned int uint32;
#endif

typedef sint8 s8;
typedef uint8 u8;
typedef sint16 s16;
typedef uint16 u16;
typedef sint32 s32;
typedef uint32 u32;

#ifndef NULL
#define NULL ((void *)0)
#endif

#ifdef VERSION_PC
#define STATIC_ASSERT(cond, name) _Static_assert(cond, #name)
#else
#define STATIC_ASSERT(cond, name) typedef char static_assert_##name[(cond) ? 1 : -1]
#endif

STATIC_ASSERT(sizeof(u32) == 4 && sizeof(u16) == 2, common_type_sizes);
#ifndef VERSION_PC
STATIC_ASSERT(sizeof(void *) == 4, common_pointer_size);
#endif

#endif /* COMMON_H */
