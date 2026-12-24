// Modified 2026-12-14 for MSVC and unaligned ARM reads.
#pragma once
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef uint8_t     byte;
typedef uint8_t     uint8;
typedef uint16_t    uint16;
typedef uint32_t    uint32;
#if defined(__arm__)
typedef uint64_t uint64 __attribute__((aligned(1), may_alias));
#else
typedef uint64_t uint64;
#endif
typedef int64_t     int64;
typedef int32_t     int32;
typedef int16_t     int16;
typedef unsigned int uint;

#if defined(_MSC_VER)
#include <intrin.h>
#else
#define __forceinline inline

#define _byteswap_ushort(x) __builtin_bswap16(x)
#define _byteswap_ulong(x)  __builtin_bswap32(x)
#define _byteswap_uint64(x) __builtin_bswap64(x)

inline static unsigned char _BitScanForward(unsigned long *index, unsigned long mask)
{
    *index = mask ? __builtin_ctz(mask) : 0;
    return mask != 0;
}

inline static unsigned char _BitScanReverse(unsigned long *index, unsigned long mask)
{
    *index = mask ? 31 - __builtin_clz(mask) : 0;
    return mask != 0;
}
#endif
