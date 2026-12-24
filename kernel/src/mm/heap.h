/* Kernel heap, backed by dlmalloc. */
#ifndef GOOS_MM_HEAP_H
#define GOOS_MM_HEAP_H

#include <stddef.h>
#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void  heap_init(void);
void *kmalloc(size_t size);
void *kcalloc(size_t nmemb, size_t size);
void *krealloc(void *ptr, size_t size);
void  kfree(void *ptr);
size_t ksize(void *ptr);
void *kmemalign(size_t align, size_t size);

/* Provided to dlmalloc. */
void *mbed_sbrk(intptr_t increment);

void heap_dump(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_MM_HEAP_H */
