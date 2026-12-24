#ifndef GOOS_PANIC_H
#define GOOS_PANIC_H

#include <stdnoreturn.h>

#ifdef __cplusplus
extern "C" {
#endif

noreturn void kernel_panic(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#ifdef __cplusplus
}
#endif

#endif
