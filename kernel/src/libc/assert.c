#include <assert.h>
#include <stdio.h>

void __assert_fail(const char *expr, const char *file, int line, const char *func) {
    printf("\n*** ASSERTION FAILED ***\n");
    printf("  %s\n  at %s:%d in %s\n", expr, file, line, func ? func : "?");
    for (;;) {
        __asm__ __volatile__("cli; hlt");
    }
}
