/* Minimal freestanding math library (software doubles). */
#include <math.h>

/* --------------------------------------------------------------------- */
/* Soft-float helpers (compiler intrinsics only; no libgcc dependency).  */
/* --------------------------------------------------------------------- */

static double f64_abs(double x) { return x < 0.0 ? -x : x; }

static u64 f64_bits(double x) {
    union { double d; u64 u; } v;
    v.d = x;
    return v.u;
}

static double f64_from_bits(u64 u) {
    union { double d; u64 u; } v;
    v.u = u;
    return v.d;
}

/* Integer multiply of 64x64 -> high 64 bits. */
static u64 mulhi(u64 a, u64 b) {
    u64 a_lo = (u32)a, a_hi = a >> 32;
    u64 b_lo = (u32)b, b_hi = b >> 32;
    u64 p0 = a_lo * b_lo;
    u64 p1 = a_lo * b_hi;
    u64 p2 = a_hi * b_lo;
    u64 p3 = a_hi * b_hi;
    u64 carry = ((p0 >> 32) + (u32)p1 + (u32)p2) >> 32;
    return p3 + (p1 >> 32) + (p2 >> 32) + carry;
}

/* exp(x) for x <= 0, used by sqrt via sqrt(x) = exp(0.5*log(x)). */
static double exp_neg(double x) {
    double term = 1.0, sum = 1.0;
    for (int n = 1; n < 60; n++) {
        term *= x / n;
        sum += term;
        if (term < 1e-20 && term > -1e-20) {
            break;
        }
    }
    return sum;
}

/* log(x) for x > 0, converges for x near 1 after range reduction. */
static double log_pos(double x) {
    if (x <= 0.0) {
        return -1e300;
    }
    /* x = m * 2^k, m in [1,2) */
    int k = 0;
    while (x >= 2.0) { x *= 0.5; k++; }
    while (x < 1.0) { x *= 2.0; k--; }
    /* atanh series on y = (x-1)/(x+1) */
    double y = (x - 1.0) / (x + 1.0);
    double y2 = y * y;
    double term = y, sum = y;
    for (int n = 3; n < 200; n += 2) {
        term *= y2;
        double add = term / n;
        sum += add;
        if (add < 1e-20 && add > -1e-20) {
            break;
        }
    }
    const double ln2 = 0.69314718055994530942;
    return 2.0 * sum + k * ln2;
}

static double go_sqrt(double x) {
    if (!(x > 0.0)) {
        return x < 0.0 ? __builtin_nan("") : x;
    }
    /* Newton on the bits: g = 0.5*(g + x/g), seeded from the exponent. */
    u64 bits = f64_bits(x);
    int exp = (int)((bits >> 52) & 0x7ff) - 1023;
    double g = f64_from_bits((u64)(1023 + exp / 2) << 52);
    for (int i = 0; i < 64; i++) {
        double ng = 0.5 * (g + x / g);
        if (ng == g) {
            break;
        }
        g = ng;
    }
    return g;
}

double sqrt(double x) { return go_sqrt(x); }
float sqrtf(float x) { return (float)go_sqrt((double)x); }

double fabs(double x) {
    return f64_abs(x);
}
float fabsf(float x) { return x < 0.0f ? -x : x; }

double floor(double x) {
    if (x >= 0.0) {
        double t = (double)(s64)x;
        return t > x ? t - 1.0 : t;
    }
    double t = (double)(s64)x;
    return t > x ? t - 1.0 : t;
}
double ceil(double x) { return -floor(-x); }
float floorf(float x) { return (float)floor((double)x); }
float ceilf(float x) { return (float)ceil((double)x); }

double fmod(double x, double y) {
    if (y == 0.0) {
        return __builtin_nan("");
    }
    double q = floor(x / y);
    return x - q * y;
}

double go_sin(double x) {
    /* Argument reduction to [-pi, pi] and Taylor series. */
    x = fmod(x, 2.0 * M_PI);
    if (x > M_PI) {
        x -= 2.0 * M_PI;
    }
    if (x < -M_PI) {
        x += 2.0 * M_PI;
    }
    double term = x, sum = x;
    for (int n = 1; n < 14; n++) {
        term *= -x * x / ((2 * n) * (2 * n + 1));
        sum += term;
        if (term < 1e-18 && term > -1e-18) {
            break;
        }
    }
    return sum;
}

double sin(double x) { return go_sin(x); }
float sinf(float x) { return (float)go_sin((double)x); }

double cos(double x) { return go_sin(x + M_PI / 2.0); }
float cosf(float x) { return (float)go_sin((double)x + M_PI / 2.0); }

double tan(double x) { return go_sin(x) / cos(x); }

double go_exp(double x) {
    /* Range-reduce to [-ln2/2, ln2/2] then Taylor. */
    const double ln2 = 0.69314718055994530942;
    s64 k = (s64)(x / ln2 + (x >= 0.0 ? 0.5 : -0.5));
    double r = x - (double)k * ln2;
    double term = 1.0, sum = 1.0;
    for (int n = 1; n < 40; n++) {
        term *= r / n;
        sum += term;
        if (term < 1e-20 && term > -1e-20) {
            break;
        }
    }
    double scale = f64_from_bits((u64)(1023 + k) << 52);
    return sum * scale;
}

double exp(double x) { return go_exp(x); }
double log(double x) { return log_pos(x); }
double pow(double x, double y) {
    if (y == 0.0) {
        return 1.0;
    }
    if (y == 1.0) {
        return x;
    }
    if (y == 2.0) {
        return x * x;
    }
    return go_exp(y * log_pos(x));
}
double atan2(double y, double x) {
    (void)y; (void)x;
    return 0.0;
}

double goos_acos(double x) {
    /* acos(x) = pi/2 - asin(x), asin via Taylor around 0 with reduction. */
    if (x > 1.0) {
        x = 1.0;
    }
    if (x < -1.0) {
        x = -1.0;
    }
    double sign = 1.0;
    if (x < 0.0) {
        sign = -1.0;
        x = -x;
    }
    double result;
    if (x > 0.7) {
        /* acos(x) = 2*asin(sqrt((1-x)/2)) */
        double s = go_sqrt((1.0 - x) * 0.5);
        double t = s, sum = s;
        for (int n = 1; n < 20; n++) {
            t *= (2 * n - 1) * (2 * n - 1) * s * s / ((2 * n) * (2 * n + 1));
            sum += t;
            if (t < 1e-18) {
                break;
            }
        }
        result = 2.0 * sum;
    } else {
        double t = x, sum = x;
        for (int n = 1; n < 30; n++) {
            t *= (2 * n - 1) * (2 * n - 1) * x * x / ((2 * n) * (2 * n + 1));
            sum += t;
            if (t < 1e-18) {
                break;
            }
        }
        result = M_PI / 2.0 - sum;
    }
    return result * sign;
}

float goos_acosf(float x) { return (float)goos_acos((double)x); }
float goos_fabsf(float x) { return x < 0.0f ? -x : x; }
double goos_fabs(double x) { return x < 0.0 ? -x : x; }

double goos_sqrt(double x) { return go_sqrt(x); }
double goos_pow(double x, double y) { return pow(x, y); }
double goos_fmod(double x, double y) { return fmod(x, y); }
double goos_floor(double x) { return floor(x); }
double goos_ceil(double x) { return ceil(x); }
double goos_cos(double x) { return cos(x); }
