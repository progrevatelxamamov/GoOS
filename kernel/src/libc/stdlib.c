#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <stdint.h>
#include <mm/heap.h>
#include <stdio.h>

noreturn void abort(void) {
    printf("\n*** abort() ***\n");
    for (;;) {
        __asm__ __volatile__("cli; hlt");
    }
}

noreturn void exit(int status) {
    (void)status;
    printf("\n*** exit(%d) ***\n", status);
    for (;;) {
        __asm__ __volatile__("cli; hlt");
    }
}

noreturn void _exit(int status) {
    exit(status);
}

int atoi(const char *s) {
    return (int)strtol(s, 0, 10);
}

long atol(const char *s) {
    return strtol(s, 0, 10);
}

long long atoll(const char *s) {
    return strtoll(s, 0, 10);
}

double atof(const char *s) {
    /* Minimal parser; the kernel has no FPU use for this yet. */
    double v = 0.0;
    int sign = 1;
    if (*s == '-') {
        sign = -1;
        s++;
    } else if (*s == '+') {
        s++;
    }
    while (isdigit((unsigned char)*s)) {
        v = v * 10.0 + (*s - '0');
        s++;
    }
    if (*s == '.') {
        s++;
        double scale = 0.1;
        while (isdigit((unsigned char)*s)) {
            v += (*s - '0') * scale;
            scale /= 10.0;
            s++;
        }
    }
    return sign * v;
}

long strtol(const char *restrict s, char **restrict end, int base) {
    return (long)strtoll(s, end, base);
}

unsigned long strtoul(const char *restrict s, char **restrict end, int base) {
    return (unsigned long)strtoull(s, end, base);
}

long long strtoll(const char *restrict s, char **restrict end, int base) {
    const char *p = s;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    int neg = 0;
    if (*p == '+' || *p == '-') {
        neg = (*p == '-');
        p++;
    }
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
    } else if (base == 0 && p[0] == '0') {
        base = 8;
    } else if (base == 0) {
        base = 10;
    }
    long long value = 0;
    for (; *p; p++) {
        int d;
        if (isdigit((unsigned char)*p)) {
            d = *p - '0';
        } else if (isalpha((unsigned char)*p)) {
            d = tolower((unsigned char)*p) - 'a' + 10;
        } else {
            break;
        }
        if (d >= base) {
            break;
        }
        value = value * base + d;
    }
    if (end) {
        *end = (char *)(*p ? p : s);
    }
    return neg ? -value : value;
}

unsigned long long strtoull(const char *restrict s, char **restrict end, int base) {
    const char *p = s;
    while (isspace((unsigned char)*p)) {
        p++;
    }
    if ((base == 0 || base == 16) && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
        base = 16;
        p += 2;
    } else if (base == 0 && p[0] == '0') {
        base = 8;
    } else if (base == 0) {
        base = 10;
    }
    unsigned long long value = 0;
    for (; *p; p++) {
        int d;
        if (isdigit((unsigned char)*p)) {
            d = *p - '0';
        } else if (isalpha((unsigned char)*p)) {
            d = tolower((unsigned char)*p) - 'a' + 10;
        } else {
            break;
        }
        if (d >= base) {
            break;
        }
        value = value * base + d;
    }
    if (end) {
        *end = (char *)(*p ? p : s);
    }
    return value;
}

int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }
long long llabs(long long x) { return x < 0 ? -x : x; }

static char *u_to_str(unsigned long long v, char *buf, int base, int neg) {
    char tmp[72];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    }
    while (v != 0) {
        int d = (int)(v % (unsigned)base);
        tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
        v /= (unsigned)base;
    }
    int i = 0;
    if (neg) {
        buf[i++] = '-';
    }
    while (n > 0) {
        buf[i++] = tmp[--n];
    }
    buf[i] = 0;
    return buf;
}

char *itoa(int value, char *buf, int base) {
    return u_to_str(value < 0 ? -(long long)value : value, buf, base, value < 0);
}

char *utoa(unsigned int value, char *buf, int base) {
    return u_to_str(value, buf, base, 0);
}

void qsort(void *base, size_t nmemb, size_t size,
           int (*cmp)(const void *, const void *)) {
    /* Insertion sort; fine for the small arrays the kernel sorts. */
    char *a = base;
    for (size_t i = 1; i < nmemb; i++) {
        for (size_t j = i; j > 0; j--) {
            char *x = a + (j - 1) * size;
            char *y = a + j * size;
            if (cmp(x, y) <= 0) {
                break;
            }
            for (size_t k = 0; k < size; k++) {
                char t = x[k];
                x[k] = y[k];
                y[k] = t;
            }
        }
    }
}

static unsigned long rand_state = 123456789UL;
int rand(void) {
    rand_state = rand_state * 6364136223846793005UL + 1442695040888963407UL;
    return (int)(((unsigned long long)rand_state >> 33));
}
char *getenv(const char *name) {
    (void)name;
    return 0; /* the kernel has no environment block yet */
}

void srand(unsigned seed) {
    rand_state = seed;
}

void *malloc(size_t size) {
    return kmalloc(size);
}

void *calloc(size_t nmemb, size_t size) {
    size_t total = nmemb * size;
    void *p = kmalloc(total);
    if (p != 0) {
        memset(p, 0, total);
    }
    return p;
}

void *realloc(void *ptr, size_t size) {
    if (ptr == 0) {
        return kmalloc(size);
    }
    if (size == 0) {
        kfree(ptr);
        return 0;
    }
    void *p = kmalloc(size);
    if (p == 0) {
        return 0;
    }
    size_t old = ksize(ptr);
    memcpy(p, ptr, old < size ? old : size);
    kfree(ptr);
    return p;
}

void free(void *ptr) {
    kfree(ptr);
}

char *strdup(const char *s) {
    size_t n = strlen(s) + 1;
    char *p = kmalloc(n);
    if (p != 0) {
        memcpy(p, s, n);
    }
    return p;
}

char *strndup(const char *s, size_t n) {
    size_t len = strnlen(s, n);
    char *p = kmalloc(len + 1);
    if (p != 0) {
        memcpy(p, s, len);
        p[len] = 0;
    }
    return p;
}
