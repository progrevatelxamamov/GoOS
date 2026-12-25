/*
 * GoOS ring-3 shell: freestanding, raw syscalls only (no libc).
 *
 * Built by kernel/GNUmakefile as a standalone static ELF and linked
 * into the kernel as a binary blob; kernel/src/elfload.c maps it
 * into a fresh user address space and kernel/src/usermode.c drops
 * the thread into ring 3 with a Linux-style initial stack.
 *
 * Commands: help, uname, exit/quit.  Input is read one byte at a
 * time from the console stdin (blocking kernel read), echoed, and
 * line-edited with backspace.
 */

typedef unsigned int u32;
typedef unsigned long long u64;
typedef unsigned long usize;

#if defined(__x86_64__)
#   define NR_READ       0
#   define NR_WRITE      1
#   define NR_EXIT_GROUP 231
#else
#   define NR_READ       3
#   define NR_WRITE      4
#   define NR_EXIT_GROUP 252
#endif

static long sys3(long nr, long a, long b, long c) {
    long ret;
#if defined(__x86_64__)
    __asm__ volatile("syscall"
                     : "=a"(ret)
                     : "a"(nr), "D"(a), "S"(b), "d"(c)
                     : "rcx", "r11", "memory");
#else
    __asm__ volatile("int $0x80"
                     : "=a"(ret)
                     : "a"(nr), "b"(a), "c"(b), "d"(c)
                     : "memory");
#endif
    return ret;
}

static long sys_read(int fd, void *buf, usize n) {
    return sys3(NR_READ, fd, (long)buf, (long)n);
}

static void sys_write_all(int fd, const char *buf, usize n) {
    while (n != 0) {
        long r = sys3(NR_WRITE, fd, (long)buf, (long)n);
        if (r <= 0) {
            break;
        }
        buf += (usize)r;
        n -= (usize)r;
    }
}

static void sys_exit(int code) __attribute__((noreturn));
static void sys_exit(int code) {
    (void)sys3(NR_EXIT_GROUP, code, 0, 0);
    for (;;) {
        __asm__ volatile("hlt");
    }
}

static usize xstrlen(const char *s) {
    usize n = 0;
    while (s[n] != 0) {
        n++;
    }
    return n;
}

static void puts1(const char *s) {
    sys_write_all(1, s, xstrlen(s));
}

static int str_eq(const char *a, const char *b) {
    usize i = 0;
    while (a[i] != 0 && a[i] == b[i]) {
        i++;
    }
    return a[i] == b[i];
}

void shell_main(long *sp) {
    (void)sp; /* initial stack: argc/argv/envp/auxv (unused here) */
    puts1("GoOS ring-3 shell. Type 'help' or 'exit'.\n");

    char line[128];
    for (;;) {
        puts1("$ ");
        usize n = 0;
        for (;;) {
            char ch = 0;
            long r = sys_read(0, &ch, 1);
            if (r <= 0) {
                continue;
            }
            if (ch == '\n' || ch == '\r') {
                sys_write_all(1, "\n", 1);
                break;
            }
            if (ch == 0x7f || ch == '\b') {
                if (n != 0) {
                    n--;
                    sys_write_all(1, "\b \b", 3);
                }
                continue;
            }
            if (n < sizeof(line) - 1) {
                line[n++] = ch;
                sys_write_all(1, &ch, 1);
            }
        }
        line[n] = 0;
        if (n == 0) {
            continue;
        }
        if (str_eq(line, "exit") || str_eq(line, "quit")) {
            sys_exit(0);
        } else if (str_eq(line, "help")) {
            puts1("commands: help, uname, exit\n");
        } else if (str_eq(line, "uname")) {
            puts1("GoOS (ring 3) on the microkernel-in-progress\n");
        } else {
            puts1("goos-sh: unknown command: ");
            puts1(line);
            puts1("\n");
        }
    }
}

#if defined(__x86_64__)
__attribute__((naked, noreturn)) void _start(void) {
    __asm__ volatile(
        "mov %%rsp, %%rdi\n\t"
        "and $-16, %%rsp\n\t"
        "call shell_main\n\t"
        "mov $231, %%eax\n\t"
        "xor %%edi, %%edi\n\t"
        "syscall\n\t"
        "hlt\n\t" ::
        : "memory");
}
#else
__attribute__((naked, noreturn)) void _start(void) {
    __asm__ volatile(
        "mov %%esp, %%eax\n\t"
        "push %%eax\n\t"
        "call shell_main\n\t"
        "add $4, %%esp\n\t"
        "mov $252, %%eax\n\t"
        "xor %%ebx, %%ebx\n\t"
        "int $0x80\n\t"
        "hlt\n\t" ::
        : "memory");
}
#endif
