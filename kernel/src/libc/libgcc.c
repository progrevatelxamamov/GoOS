/*
 * Compiler runtime helpers.
 *
 * GCC emits calls to these routines when the target has no native
 * instruction for the operation (64-bit division on IA-32, 128-bit
 * division on any 32-bit target, and so on).  A kernel cannot link
 * libgcc, so the small set we need is implemented here.
 */

#include <base.h>

#define BITS_PER_WORD 64
#define WORD_TYPE u64

typedef unsigned int UItype __attribute__((mode(DI)));
typedef unsigned int SItype __attribute__((mode(DI)));

/* --------------------------------------------------------------------- */
/* 64-bit unsigned division                                               */
/* --------------------------------------------------------------------- */

static u64 udivmod64(u64 n, u64 d, u64 *rem) {
    if (d == 0) {
        if (rem != 0) {
            *rem = 0;
        }
        return ~0ULL;
    }
    if (n < d) {
        if (rem != 0) {
            *rem = n;
        }
        return 0;
    }

    /* Bit-by-bit long division; simple and always correct. */
    u64 q = 0;
    u64 r = 0;
    for (int i = 63; i >= 0; i--) {
        r <<= 1;
        r |= (n >> i) & 1ULL;
        if (r >= d) {
            r -= d;
            q |= 1ULL << i;
        }
    }
    if (rem != 0) {
        *rem = r;
    }
    return q;
}

u64 __udivdi3(u64 n, u64 d) {
    return udivmod64(n, d, 0);
}

u64 __umoddi3(u64 n, u64 d) {
    u64 r;
    udivmod64(n, d, &r);
    return r;
}

u64 __udivmoddi4(u64 n, u64 d, u64 *rem) {
    return udivmod64(n, d, rem);
}

/* --------------------------------------------------------------------- */
/* 64-bit signed division                                                 */
/* --------------------------------------------------------------------- */

static s64 sdivmod64(s64 a, s64 b, s64 *rem) {
    int neg = 0;
    u64 ua, ub;
    if (a < 0) {
        ua = (u64)(-a);
        neg ^= 1;
    } else {
        ua = (u64)a;
    }
    if (b < 0) {
        ub = (u64)(-b);
        neg ^= 1;
    } else {
        ub = (u64)b;
    }
    u64 ur;
    u64 q = udivmod64(ua, ub, &ur);
    if (rem != 0) {
        *rem = neg ? -(s64)ur : (s64)ur;
    }
    return neg ? -(s64)q : (s64)q;
}

s64 __divdi3(s64 a, s64 b) {
    return sdivmod64(a, b, 0);
}

s64 __moddi3(s64 a, s64 b) {
    s64 r;
    sdivmod64(a, b, &r);
    return r;
}

/* Find first set bit: returns index+1 of the lowest set bit, or 0. */
int __ffsdi2(u64 x) {
    if (x == 0) {
        return 0;
    }
    int n = 1;
    while ((x & 1ULL) == 0) {
        x >>= 1;
        n++;
    }
    return n;
}
