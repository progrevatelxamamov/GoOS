#ifndef GOOS_STDIO_H
#define GOOS_STDIO_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Backend hook, implemented by the console driver. */
void go_stdio_putchar(char c);
void go_stdio_puts(const char *s);

int putchar(int c);
int puts(const char *s);
int printf(const char *restrict fmt, ...) __attribute__((format(printf, 1, 2)));
int vprintf(const char *restrict fmt, va_list ap) __attribute__((format(printf, 1, 0)));
int sprintf(char *restrict buf, const char *restrict fmt, ...) __attribute__((format(printf, 2, 3)));
int snprintf(char *restrict buf, size_t size, const char *restrict fmt, ...) __attribute__((format(printf, 3, 4)));
int vsnprintf(char *restrict buf, size_t size, const char *restrict fmt, va_list ap) __attribute__((format(printf, 3, 0)));
int vsprintf(char *restrict buf, const char *restrict fmt, va_list ap) __attribute__((format(printf, 2, 0)));

/* --- Minimal FILE stream (memory-backed, used by libelf) ------------- */
#define SEEK_SET 0
#define SEEK_CUR 1
#define SEEK_END 2
#define EOF (-1)

typedef struct _GOOS_FILE {
    const uint8_t *base;
    uint64_t size;
    uint64_t pos;
    int error;
} FILE;

FILE *fmemopen(void *buf, size_t size, const char *mode);
size_t fread(void *ptr, size_t size, size_t nmemb, FILE *stream);
size_t fwrite(const void *ptr, size_t size, size_t nmemb, FILE *stream);
int fseek(FILE *stream, long offset, int whence);
long ftell(FILE *stream);
void rewind(FILE *stream);
int feof(FILE *stream);
int ferror(FILE *stream);
int fclose(FILE *stream);
int fileno(FILE *stream);
int fflush(FILE *stream);
int fprintf(FILE *stream, const char *restrict fmt, ...) __attribute__((format(printf, 2, 3)));
int fputc(int c, FILE *stream);
int fputs(const char *s, FILE *stream);
extern FILE *stderr;

#ifdef __cplusplus
}
#endif

#endif
