#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <stdbool.h>
#include <limits.h>
#include <mm/heap.h>

/* Standard error stream for libraries that use stdio. */
FILE *stderr = 0;

/* Implemented by the console driver. */
void console_write(const char *buf, size_t len);

void go_stdio_putchar(char c) {
    console_write(&c, 1);
}

void go_stdio_puts(const char *s) {
    console_write(s, strlen(s));
}

int fflush(FILE *stream) {
    (void)stream;
    return 0; /* console output is unbuffered */
}

int putchar(int c) {
    go_stdio_putchar((char)c);
    return (unsigned char)c;
}

int puts(const char *s) {
    go_stdio_puts(s);
    go_stdio_putchar('\n');
    return 0;
}

/* ------------------------------------------------------------------------- */

struct fmt_out {
    char *buf;
    size_t size;
    size_t pos;
    bool overflow;
};

static void fmt_emit(struct fmt_out *o, char c) {
    if (o->buf != 0) {
        if (o->pos + 1 < o->size) {
            o->buf[o->pos] = c;
        } else if (o->pos + 1 == o->size) {
            o->overflow = true;
        }
    }
    o->pos++;
}

static void fmt_emit_str(struct fmt_out *o, const char *s, size_t len) {
    for (size_t i = 0; i < len; i++) {
        fmt_emit(o, s[i]);
    }
}

static void fmt_pad(struct fmt_out *o, char c, int n) {
    for (int i = 0; i < n; i++) {
        fmt_emit(o, c);
    }
}

static char *fmt_uint(char *tmp, unsigned long long v, unsigned base, bool upper) {
    const char *digits = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    char *p = tmp;
    if (v == 0) {
        *p++ = '0';
    }
    while (v != 0) {
        *p++ = digits[v % base];
        v /= base;
    }
    /* reverse */
    for (char *a = tmp, *b = p - 1; a < b; a++, b--) {
        char t = *a;
        *a = *b;
        *b = t;
    }
    *p = 0;
    return tmp;
}

static void fmt_number(struct fmt_out *o, unsigned long long v, unsigned base,
                       bool upper, bool is_signed, bool negative, int width,
                       int precision, bool left, bool zero_pad, bool plus,
                       bool space, bool alt) {
    char raw[72];
    const char *prefix = "";
    char sign = 0;

    if (is_signed && negative) {
        sign = '-';
    } else if (plus) {
        sign = '+';
    } else if (space) {
        sign = ' ';
    }

    char *digits = fmt_uint(raw, v, base, upper);
    size_t digits_len = strlen(digits);

    if (precision >= 0 && (size_t)precision > digits_len) {
        digits_len = (size_t)precision;
    }

    if (alt && base == 16) {
        prefix = upper ? "0X" : "0x";
    } else if (alt && base == 8) {
        prefix = "0";
    }

    size_t prefix_len = strlen(prefix);
    int len = (int)(digits_len + prefix_len + (sign ? 1 : 0));
    int padding = width > len ? width - len : 0;

    if (!left) {
        if (zero_pad && precision < 0) {
            if (sign) {
                fmt_emit(o, sign);
                sign = 0;
            }
            fmt_emit_str(o, prefix, prefix_len);
            fmt_pad(o, '0', padding);
            fmt_pad(o, '0', (int)(digits_len - strlen(digits)));
            fmt_emit_str(o, digits, strlen(digits));
            return;
        }
        fmt_pad(o, ' ', padding);
    }

    if (sign) {
        fmt_emit(o, sign);
    }
    fmt_emit_str(o, prefix, prefix_len);
    fmt_pad(o, '0', (int)(digits_len - strlen(digits)));
    fmt_emit_str(o, digits, strlen(digits));

    if (left) {
        fmt_pad(o, ' ', padding);
    }
}

static void fmt_format(struct fmt_out *o, const char *fmt, va_list ap) {
    for (const char *p = fmt; *p; p++) {
        if (*p != '%') {
            fmt_emit(o, *p);
            continue;
        }
        p++;
        if (*p == '%') {
            fmt_emit(o, '%');
            continue;
        }

        bool left = false, zero_pad = false, plus = false, space = false, alt = false;
        int width = 0, precision = -1;

        for (;; p++) {
            if (*p == '-') {
                left = true;
            } else if (*p == '0') {
                zero_pad = true;
            } else if (*p == '+') {
                plus = true;
            } else if (*p == ' ') {
                space = true;
            } else if (*p == '#') {
                alt = true;
            } else {
                break;
            }
        }

        if (*p == '*') {
            width = va_arg(ap, int);
            if (width < 0) {
                left = true;
                width = -width;
            }
            p++;
        } else {
            while (*p >= '0' && *p <= '9') {
                width = width * 10 + (*p - '0');
                p++;
            }
        }

        if (*p == '.') {
            p++;
            precision = 0;
            if (*p == '*') {
                precision = va_arg(ap, int);
                p++;
            } else {
                while (*p >= '0' && *p <= '9') {
                    precision = precision * 10 + (*p - '0');
                    p++;
                }
            }
        }

        char length = 0;
        if (*p == 'l' || *p == 'z' || *p == 'j' || *p == 't' || *p == 'h') {
            length = *p;
            p++;
            if (length == 'l' && *p == 'l') {
                length = 'L';
                p++;
            }
        }

        bool upper = false;
        unsigned long long value = 0;
        long long svalue = 0;
        bool is_signed = false, negative = false;

        switch (*p) {
        case 'c': {
            char c = (char)va_arg(ap, int);
            if (!left) {
                fmt_pad(o, ' ', width - 1);
            }
            fmt_emit(o, c);
            if (left) {
                fmt_pad(o, ' ', width - 1);
            }
            break;
        }
        case 's': {
            const char *s = va_arg(ap, const char *);
            if (s == 0) {
                s = "(null)";
            }
            size_t len = strlen(s);
            if (precision >= 0 && (size_t)precision < len) {
                len = (size_t)precision;
            }
            if (!left) {
                fmt_pad(o, ' ', width - (int)len);
            }
            fmt_emit_str(o, s, len);
            if (left) {
                fmt_pad(o, ' ', width - (int)len);
            }
            break;
        }
        case 'p': {
            uintptr_t v = (uintptr_t)va_arg(ap, void *);
            if (v == 0) {
                const char *nil = "(nil)";
                if (!left) {
                    fmt_pad(o, ' ', width - 5);
                }
                fmt_emit_str(o, nil, 5);
                if (left) {
                    fmt_pad(o, ' ', width - 5);
                }
            } else {
                fmt_number(o, (unsigned long long)v, 16, false, false, false,
                           width, -1, left, zero_pad, false, false, true);
            }
            break;
        }
        case 'd':
        case 'i':
            is_signed = true;
            if (length == 'l' || length == 'L' || length == 'j' || length == 't') {
                svalue = (length == 'L') ? va_arg(ap, long long) : (long long)va_arg(ap, long);
            } else if (length == 'z') {
                svalue = (long long)va_arg(ap, size_t);
            } else {
                svalue = va_arg(ap, int);
            }
            negative = svalue < 0;
            value = negative ? (unsigned long long)(-svalue) : (unsigned long long)svalue;
            fmt_number(o, value, 10, false, is_signed, negative, width, precision,
                       left, zero_pad, plus, space, false);
            break;
        case 'u':
            if (length == 'l' || length == 'L' || length == 'j' || length == 't') {
                value = (length == 'L') ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned long);
            } else if (length == 'z') {
                value = va_arg(ap, size_t);
            } else {
                value = va_arg(ap, unsigned int);
            }
            fmt_number(o, value, 10, false, false, false, width, precision,
                       left, zero_pad, false, false, false);
            break;
        case 'x':
            upper = false;
            goto hex;
        case 'X':
            upper = true;
            goto hex;
        hex:
            if (length == 'l' || length == 'L' || length == 'j' || length == 't') {
                value = (length == 'L') ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned long);
            } else if (length == 'z') {
                value = va_arg(ap, size_t);
            } else {
                value = va_arg(ap, unsigned int);
            }
            fmt_number(o, value, 16, upper, false, false, width, precision,
                       left, zero_pad, false, false, alt);
            break;
        case 'o':
            if (length == 'l' || length == 'L' || length == 'j' || length == 't') {
                value = (length == 'L') ? va_arg(ap, unsigned long long) : va_arg(ap, unsigned long);
            } else if (length == 'z') {
                value = va_arg(ap, size_t);
            } else {
                value = va_arg(ap, unsigned int);
            }
            fmt_number(o, value, 8, false, false, false, width, precision,
                       left, zero_pad, false, false, alt);
            break;
        case 'b':
            value = va_arg(ap, unsigned int);
            fmt_number(o, value, 2, false, false, false, width, precision,
                       left, zero_pad, false, false, false);
            break;
        default:
            fmt_emit(o, '%');
            fmt_emit(o, *p);
            break;
        }
    }
}

static int do_format(char *buf, size_t size, const char *fmt, va_list ap) {
    struct fmt_out o = { .buf = buf, .size = size, .pos = 0, .overflow = false };
    fmt_format(&o, fmt, ap);
    if (buf != 0) {
        size_t term = o.pos < size ? o.pos : size - 1;
        buf[term] = 0;
    }
    return (int)o.pos;
}

int vfprintf_backend(char *buf, size_t size, const char *fmt, va_list ap) {
    return do_format(buf, size, fmt, ap);
}

int vsnprintf(char *restrict buf, size_t size, const char *restrict fmt, va_list ap) {
    if (size == 0) {
        return 0;
    }
    return do_format(buf, size, fmt, ap);
}

int vsprintf(char *restrict buf, const char *restrict fmt, va_list ap) {
    return do_format(buf, (size_t)-1, fmt, ap);
}

int snprintf(char *restrict buf, size_t size, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(buf, size, fmt, ap);
    va_end(ap);
    return n;
}

int sprintf(char *restrict buf, const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vsprintf(buf, fmt, ap);
    va_end(ap);
    return n;
}

int vprintf(const char *restrict fmt, va_list ap) {
    char buf[256];
    int n = do_format(buf, sizeof(buf), fmt, ap);
    go_stdio_puts(buf);
    return n;
}

int printf(const char *restrict fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int n = vprintf(fmt, ap);
    va_end(ap);
    return n;
}

/* --- Minimal FILE stream (memory backed) -------------------------------- */

FILE *fmemopen(void *buf, size_t size, const char *mode) {
    (void)mode;
    if (buf == 0) {
        return 0;
    }
    FILE *f = kmalloc(sizeof(FILE));
    if (f == 0) {
        return 0;
    }
    f->base = (const u8 *)buf;
    f->size = size;
    f->pos = 0;
    f->error = 0;
    return f;
}

size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream) {
    if (stream == 0 || ptr == 0) {
        return 0;
    }
    uint64_t total = (uint64_t)size * nmemb;
    uint64_t avail = stream->size > stream->pos ? stream->size - stream->pos : 0;
    if (total > avail) {
        total = avail;
    }
    if (total != 0) {
        memcpy(ptr, stream->base + stream->pos, (size_t)total);
        stream->pos += total;
    }
    return (size_t)(size != 0 ? total / size : 0);
}

size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream) {
    (void)ptr;
    (void)size;
    (void)nmemb;
    (void)stream;
    return 0;
}

int fseek(FILE *stream, long offset, int whence) {
    if (stream == 0) {
        return -1;
    }
    s64 base;
    switch (whence) {
    case SEEK_SET: base = 0; break;
    case SEEK_CUR: base = (s64)stream->pos; break;
    case SEEK_END: base = (s64)stream->size; break;
    default: return -1;
    }
    s64 n = base + offset;
    if (n < 0) {
        return -1;
    }
    stream->pos = (u64)n;
    return 0;
}

long ftell(FILE *stream) {
    return stream != 0 ? (long)stream->pos : -1;
}

void rewind(FILE *stream) {
    if (stream != 0) {
        stream->pos = 0;
    }
}

int feof(FILE *stream) {
    return stream == 0 || stream->pos >= stream->size;
}

int ferror(FILE *stream) {
    return stream != 0 ? stream->error : 1;
}

int fclose(FILE *stream) {
    if (stream != 0) {
        kfree(stream);
    }
    return 0;
}

int fileno(FILE *stream) {
    (void)stream;
    return -1;
}

int fprintf(FILE *stream, const char *restrict fmt, ...) {
    (void)stream;
    char buf[256];
    va_list ap;
    va_start(ap, fmt);
    int n = do_format(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    console_write(buf, (size_t)n);
    return n;
}

int fputc(int c, FILE *stream) {
    (void)stream;
    char ch = (char)c;
    console_write(&ch, 1);
    return c;
}

int fputs(const char *s, FILE *stream) {
    (void)stream;
    size_t n = 0;
    while (s[n] != 0) {
        n++;
    }
    console_write(s, n);
    return (int)n;
}
