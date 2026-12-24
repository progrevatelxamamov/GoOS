#include <panic.h>
#include <stdio.h>
#include <stdarg.h>

noreturn void kernel_panic(const char *fmt, ...) {
    __asm__ __volatile__("cli" ::: "memory");
    printf("\n\n========== KERNEL PANIC ==========\n");
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n==================================\n");
    for (;;) {
        __asm__ __volatile__("hlt" ::: "memory");
    }
    __builtin_unreachable();
}
