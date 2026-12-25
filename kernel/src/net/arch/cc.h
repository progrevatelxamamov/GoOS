/*
 * lwIP arch/cc.h for GoOS: type mappings onto kernel base types,
 * little-endian byte-order helpers, printf diagnostics, and a
 * halting platform assert.
 */
#ifndef LWIP_ARCH_CC_H
#define LWIP_ARCH_CC_H

#include <base.h>
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef u8  u8_t;
typedef s8  s8_t;
typedef u16 u16_t;
typedef s16 s16_t;
typedef u32 u32_t;
typedef s32 s32_t;
typedef u64 u64_t;
typedef s64 s64_t;

typedef uintptr_t mem_ptr_t;

/* memcmp/memset/memcpy come from the kernel libc <string.h>. */

#ifndef BYTE_ORDER
#define BYTE_ORDER LITTLE_ENDIAN
#endif

#define LWIP_PLATFORM_BYTESWAP 0
#define LWIP_PLATFORM_HTONS(x) ((u16_t)__builtin_bswap16((u16_t)(x)))
#define LWIP_PLATFORM_HTONL(x) ((u32_t)__builtin_bswap32((u32_t)(x)))
#define LWIP_PLATFORM_NTOHS(x) LWIP_PLATFORM_HTONS(x)
#define LWIP_PLATFORM_NTOHL(x) LWIP_PLATFORM_HTONL(x)

/* The kernel inttypes.h lacks PRI*PTR, so lwIP formats are local. */
#define LWIP_NO_INTTYPES_H 1
#ifndef X8_F
#define X8_F  "02x"
#define U16_F "u"
#define S16_F "d"
#define X16_F "x"
#define U32_F "u"
#define S32_F "d"
#define X32_F "x"
#define SZT_F "u"
#define U64_F "llu"
#define S64_F "lld"
#define X64_F "llx"
#endif

/* Use the kernel <errno.h> (Linux x86 values) for lwIP sockets. */
#define LWIP_ERRNO_STDINCLUDE 1

#define LWIP_RAND() ((u32_t)rand())

#define LWIP_PLATFORM_DIAG(x) do { printf x; } while (0)

#define LWIP_PLATFORM_ASSERT(x)                                        \
    do {                                                               \
        if (!(x)) {                                                    \
            printf("lwIP assertion \"%s\" failed\n", #x);              \
            for (;;) {                                                 \
                __asm__ __volatile__("cli; hlt" ::: "memory");         \
            }                                                          \
        }                                                              \
    } while (0)

#endif /* LWIP_ARCH_CC_H */
