#include <panic.h>
#include <symtab.h>
#include <stdio.h>
#include <stdarg.h>

/* Walk the frame-pointer chain (the kernel is built with
 * -fno-omit-frame-pointer) and print return addresses, symbolised when
 * the kernel ELF module is present. */
static void panic_backtrace(void) {
    uintptr_t *rbp = (uintptr_t *)__builtin_frame_address(0);
    printf("\nBacktrace:\n");
    for (int depth = 0; depth < 24 && rbp != 0; depth++) {
        uintptr_t ret = rbp[1];
        const char *name = 0;
        u64 off = 0;
        const char *file = 0;
        u32 line = 0;
        bool have_line = ret != 0 && sym_dwarf_lookup(ret, &file, &line);
        if (ret != 0 && sym_lookup(ret, &name, &off)) {
            if (have_line) {
                printf("  #%u %p %s+0x%llx (%s:%u)\n", (unsigned)depth, (void *)ret,
                       name, (unsigned long long)off, file, (unsigned)line);
            } else {
                printf("  #%u %p %s+0x%llx\n", (unsigned)depth, (void *)ret,
                       name, (unsigned long long)off);
            }
        } else if (have_line) {
            printf("  #%u %p (%s:%u)\n", (unsigned)depth, (void *)ret,
                   file, (unsigned)line);
        } else {
            printf("  #%u %p\n", (unsigned)depth, (void *)ret);
        }
        uintptr_t next = rbp[0];
        if (next <= (uintptr_t)rbp) {
            break;
        }
        rbp = (uintptr_t *)next;
    }
}

noreturn void kernel_panic(const char *fmt, ...) {
    __asm__ __volatile__("cli" ::: "memory");
    printf("\n\n========== KERNEL PANIC ==========\n");
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    printf("\n");
    panic_backtrace();
    printf("==================================\n");
    for (;;) {
        __asm__ __volatile__("hlt" ::: "memory");
    }
    __builtin_unreachable();
}
