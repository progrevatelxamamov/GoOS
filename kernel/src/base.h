/* GoOS base definitions. */
#ifndef GOOS_BASE_H
#define GOOS_BASE_H

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include <stdnoreturn.h>

/* Convenience integer typedefs. */
typedef uint8_t  u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef int8_t   s8;
typedef int16_t  s16;
typedef int32_t  s32;
typedef int64_t  s64;

typedef uintptr_t uptr;
typedef intptr_t  sptr;

/* Physical addresses are always 64-bit, even on the IA-32 profile. */
typedef u64 phys_addr_t;
typedef uintptr_t virt_addr_t;

#define GOPACKED      __attribute__((packed))
#define GOUSED        __attribute__((used))
#define GONORETURN    __attribute__((noreturn))
#define GOINLINE      __attribute__((always_inline)) static inline
#define GOINLINEINLINE __attribute__((always_inline)) static inline
#define GOALIGN(x)    __attribute__((aligned(x)))
#define GOSECTION(x)  __attribute__((section(x)))
#define GOWEAK        __attribute__((weak))
#define GOCONST       __attribute__((const))
#define GOPURE        __attribute__((pure))
#define GOMALLOC       __attribute__((malloc))
#define GOPRINTF(a, b) __attribute__((format(printf, a, b)))
#define GONORETURN_ATTR __attribute__((noreturn))

#define GO_ALIGN_UP(x, a)   (((x) + (a) - 1) & ~((a) - 1))
#define GO_ALIGN_DOWN(x, a) ((x) & ~((a) - 1))
#define GO_IS_ALIGNED(x, a) (((x) & ((a) - 1)) == 0)
#define GO_MIN(a, b)        ((a) < (b) ? (a) : (b))
#define GO_MAX(a, b)        ((a) > (b) ? (a) : (b))
#define GO_CLAMP(v, lo, hi) (GO_MIN(GO_MAX((v), (lo)), (hi)))
#define GO_ARRAY_SIZE(a)    (sizeof(a) / sizeof((a)[0]))
#define GO_FIELD_SZ(t, f)   sizeof(((t *)0)->f)
#define GO_OFFSET_OF(t, f)  offsetof(t, f)
#define GO_CONTAINER_OF(ptr, type, field) \
    ((type *)((char *)(ptr) - GO_OFFSET_OF(type, field)))

#define GO_LIKELY(x)   __builtin_expect(!!(x), 1)
#define GO_UNLIKELY(x) __builtin_expect(!!(x), 0)

#define GO_BITS(n) ((1ULL << (n)) - 1)

#endif /* GOOS_BASE_H */
