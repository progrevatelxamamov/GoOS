#ifndef GOOS_STDLIB_H
#define GOOS_STDLIB_H

#include <stddef.h>
#include <stdnoreturn.h>

#ifdef __cplusplus
extern "C" {
#endif

noreturn void abort(void);
noreturn void exit(int status);
noreturn void _exit(int status);

int atoi(const char *s);
long atol(const char *s);
long long atoll(const char *s);
long strtol(const char *restrict s, char **restrict end, int base);
unsigned long strtoul(const char *restrict s, char **restrict end, int base);
long long strtoll(const char *restrict s, char **restrict end, int base);
unsigned long long strtoull(const char *restrict s, char **restrict end, int base);
double atof(const char *s);

int abs(int x);
long labs(long x);
long long llabs(long long x);

char *itoa(int value, char *buf, int base);
char *utoa(unsigned int value, char *buf, int base);

void qsort(void *base, size_t nmemb, size_t size,
           int (*cmp)(const void *, const void *));

int rand(void);
char *getenv(const char *name);
void srand(unsigned seed);

/* Kernel heap wrappers (implemented in mm/heap.c). */
void *malloc(size_t size);
void *calloc(size_t nmemb, size_t size);
void *realloc(void *ptr, size_t size);
void  free(void *ptr);

#ifdef __cplusplus
}
#endif

#endif
