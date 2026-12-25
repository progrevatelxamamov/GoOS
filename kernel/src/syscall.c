/*
 * Linux x86-64 ABI syscall layer.
 *
 * The full Linux syscall table is registered below.  Handlers that are not
 * implemented yet return -ENOSYS, which is what Linux does for unsupported
 * calls.  The goal is to grow this table until common userspace runs.
 */

#include <syscall.h>
#include <errno.h>
#include <string.h>
#include <stdio.h>
#include <mm/heap.h>
#include <mm/vmm.h>
#include <vfs.h>
#include <drivers/rtc.h>
#include <power.h>
#include <sched.h>
#include <arch/x86/timer.h>
#include <arch/x86/cpu.h>
#include <arch/x86/interrupt.h>

#define LINUX_SYS_NAME_MAX 64

struct linux_stat {
    u64 st_dev;
    u64 st_ino;
    u64 st_nlink;
    u32 st_mode;
    u32 st_uid;
    u32 st_gid;
    u32 __pad0;
    u64 st_rdev;
    s64 st_size;
    s64 st_blksize;
    s64 st_blocks;
    u64 st_atime;
    u64 st_atime_nsec;
    u64 st_mtime;
    u64 st_mtime_nsec;
    u64 st_ctime;
    u64 st_ctime_nsec;
    s64 __unused[3];
} GOPACKED;

typedef s64 (*syscall_fn)(u64, u64, u64, u64, u64, u64);

static s64 sys_read(u64 fd, u64 buf, u64 count, u64, u64, u64) {
    return vfs_read((int)fd, (void *)(uintptr_t)buf, (size_t)count);
}

static s64 sys_write(u64 fd, u64 buf, u64 count, u64, u64, u64) {
    return vfs_write((int)fd, (const void *)(uintptr_t)buf, (size_t)count);
}

static s64 sys_open(u64 path, u64 flags, u64 mode, u64, u64, u64) {
    (void)mode;
    return vfs_open((const char *)(uintptr_t)path, (u32)flags);
}

static s64 sys_openat(u64 dirfd, u64 path, u64 flags, u64 mode, u64, u64) {
    (void)dirfd;
    (void)mode;
    return vfs_open((const char *)(uintptr_t)path, (u32)flags);
}

static s64 sys_close(u64 fd, u64, u64, u64, u64, u64) {
    return vfs_close((int)fd);
}

static s64 sys_lseek(u64 fd, u64 offset, u64 whence, u64, u64, u64) {
    return vfs_seek((int)fd, (s64)offset, (int)whence);
}

static s64 sys_ioctl(u64 fd, u64 request, u64 arg, u64, u64, u64) {
    return vfs_ioctl((int)fd, request, (void *)(uintptr_t)arg);
}

static s64 sys_access(u64 path, u64 mode, u64, u64, u64, u64) {
    (void)mode;
    struct vfs_node *n = vfs_lookup((const char *)(uintptr_t)path);
    return n != 0 ? 0 : -ENOENT;
}

static s64 sys_getpid(u64, u64, u64, u64, u64, u64) {
    return 1;
}

static s64 sys_getppid(u64, u64, u64, u64, u64, u64) {
    return 0;
}

static s64 sys_gettid(u64, u64, u64, u64, u64, u64) {
    struct thread *t = thread_current();
    return t != 0 ? (s64)t->id : 1;
}

static s64 sys_getuid(u64, u64, u64, u64, u64, u64) { return 0; }
static s64 sys_getgid(u64, u64, u64, u64, u64, u64) { return 0; }
static s64 sys_geteuid(u64, u64, u64, u64, u64, u64) { return 0; }
static s64 sys_getegid(u64, u64, u64, u64, u64, u64) { return 0; }

static s64 sys_exit(u64 code, u64, u64, u64, u64, u64) {
    printf("syscall: exit(%llu)\n", (unsigned long long)code);
    thread_exit();
    return 0;
}

static s64 sys_exit_group(u64 code, u64, u64, u64, u64, u64) {
    return sys_exit(code, 0, 0, 0, 0, 0);
}

static s64 sys_uname(u64 buf, u64, u64, u64, u64, u64) {
    char *b = (char *)(uintptr_t)buf;
    memset(b, 0, 65 * 6);
    strcpy(b + 0, "GoOS");
    strcpy(b + 65, "goos");
    strcpy(b + 130, "1.0");
    strcpy(b + 195, "1.0.0");
    strcpy(b + 260, "x86_64");
    strcpy(b + 325, "(none)");
    return 0;
}

static s64 sys_clock_gettime(u64 clk, u64 ts, u64, u64, u64, u64) {
    struct {
        u64 sec;
        u64 nsec;
    } *t = (void *)(uintptr_t)ts;
    u64 ns;
    switch (clk) {
    case 0: /* CLOCK_REALTIME */
        ns = rtc_realtime_ns();
        break;
    case 1: /* CLOCK_MONOTONIC */
    case 4: /* CLOCK_MONOTONIC_RAW */
        ns = timer_monotonic_ns();
        break;
    default:
        return -EINVAL;
    }
    t->sec = ns / 1000000000ULL;
    t->nsec = ns % 1000000000ULL;
    return 0;
}

static s64 sys_time(u64 tloc, u64, u64, u64, u64, u64) {
    u64 t = rtc_unix_time();
    if (tloc != 0) {
        *(u64 *)(uintptr_t)tloc = t;
    }
    return (s64)t;
}

/* Linux reboot(2): cmd in a3.  POWER_OFF/RESTART/HALT never return. */
static s64 sys_reboot(u64 magic1, u64 magic2, u64 cmd, u64, u64, u64) {
    (void)magic1;
    (void)magic2;
    switch (cmd) {
    case 0x4321fedcULL: /* LINUX_REBOOT_CMD_POWER_OFF */
        kernel_poweroff();
        break;
    case 0x1234567ULL: /* LINUX_REBOOT_CMD_RESTART */
        kernel_reboot();
        break;
    case 0xcdef0123ULL: /* LINUX_REBOOT_CMD_HALT */
        kernel_halt();
        break;
    default:
        return -EINVAL;
    }
    return 0; /* unreachable */
}

static s64 sys_gettimeofday(u64 tv, u64 tz, u64, u64, u64, u64) {
    (void)tz;
    struct {
        u64 sec;
        u64 usec;
    } *t = (void *)(uintptr_t)tv;
    u64 ns = rtc_realtime_ns();
    t->sec = ns / 1000000000ULL;
    t->usec = (ns % 1000000000ULL) / 1000ULL;
    return 0;
}

static s64 sys_nanosleep(u64 req, u64 rem, u64, u64, u64, u64) {
    struct {
        u64 sec;
        u64 nsec;
    } *t = (void *)(uintptr_t)req;
    u64 ms = t->sec * 1000ULL + (t->nsec + 999999ULL) / 1000000ULL;
    thread_sleep(ms);
    if (rem != 0) {
        struct {
            u64 sec;
            u64 nsec;
        } *r = (void *)(uintptr_t)rem;
        r->sec = 0;
        r->nsec = 0;
    }
    return 0;
}

static s64 sys_brk(u64 addr, u64, u64, u64, u64, u64) {
    (void)addr;
    errno = ENOSYS;
    return -ENOSYS;
}

static s64 sys_mmap(u64 addr, u64 len, u64 prot, u64 flags, u64 fd, u64 off) {
    (void)prot;
    (void)flags;
    (void)fd;
    (void)off;
    if (len == 0) {
        errno = EINVAL;
        return -EINVAL;
    }
    void *p = kmalloc((size_t)len);
    if (p == 0) {
        errno = ENOMEM;
        return -ENOMEM;
    }
    (void)addr;
    return (s64)(uintptr_t)p;
}

static s64 sys_munmap(u64 addr, u64 len, u64, u64, u64, u64) {
    if (addr != 0) {
        kfree((void *)(uintptr_t)addr);
    }
    (void)len;
    return 0;
}

static s64 sys_mprotect(u64, u64, u64, u64, u64, u64) { return 0; }

static s64 sys_arch_prctl(u64 code, u64 addr, u64, u64, u64, u64) {
    (void)addr;
    if (code == 0x1003 /* ARCH_SET_GS */ || code == 0x1002 /* ARCH_SET_FS */) {
        return 0;
    }
    errno = EINVAL;
    return -EINVAL;
}

static s64 sys_set_tid_address(u64, u64, u64, u64, u64, u64) {
    struct thread *t = thread_current();
    return t != 0 ? (s64)t->id : 1;
}

static s64 sys_fstat(u64 fd, u64 buf, u64, u64, u64, u64) {
    struct file *f = fd_get((int)fd);
    if (f == 0) {
        errno = EBADF;
        return -EBADF;
    }
    struct linux_stat *st = (struct linux_stat *)(uintptr_t)buf;
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = (u64)(uintptr_t)f->node;
    st->st_mode = 0100644;
    st->st_nlink = 1;
    st->st_uid = 0;
    st->st_gid = 0;
    st->st_size = (s64)(f->node ? f->node->size : 0);
    st->st_blksize = 4096;
    st->st_blocks = (st->st_size + 511) / 512;
    return 0;
}

static s64 sys_stat(u64 path, u64 buf, u64, u64, u64, u64) {
    struct vfs_node *n = vfs_lookup((const char *)(uintptr_t)path);
    if (n == 0) {
        errno = ENOENT;
        return -ENOENT;
    }
    struct linux_stat *st = (struct linux_stat *)(uintptr_t)buf;
    memset(st, 0, sizeof(*st));
    st->st_dev = 1;
    st->st_ino = (u64)(uintptr_t)n;
    st->st_mode = 0100644;
    st->st_nlink = 1;
    st->st_size = (s64)n->size;
    st->st_blksize = 4096;
    st->st_blocks = (st->st_size + 511) / 512;
    return 0;
}

static s64 sys_writev(u64 fd, u64 iov, u64 cnt, u64, u64, u64) {
    struct iovec { void *base; size_t len; };
    struct iovec *v = (struct iovec *)(uintptr_t)iov;
    s64 total = 0;
    for (u64 i = 0; i < cnt; i++) {
        s64 n = vfs_write((int)fd, v[i].base, v[i].len);
        if (n < 0) {
            return n;
        }
        total += n;
    }
    return total;
}

static s64 sys_readv(u64 fd, u64 iov, u64 cnt, u64, u64, u64) {
    struct iovec { void *base; size_t len; };
    struct iovec *v = (struct iovec *)(uintptr_t)iov;
    s64 total = 0;
    for (u64 i = 0; i < cnt; i++) {
        s64 n = vfs_read((int)fd, v[i].base, v[i].len);
        if (n < 0) {
            return n;
        }
        total += n;
        if ((size_t)n < v[i].len) {
            break;
        }
    }
    return total;
}

static s64 sys_dup(u64 fd, u64, u64, u64, u64, u64) {
    struct file *f = fd_get((int)fd);
    if (f == 0) {
        errno = EBADF;
        return -EBADF;
    }
    struct file copy = *f;
    return fd_alloc(&copy);
}

static s64 sys_dup2(u64 oldfd, u64 newfd, u64, u64, u64, u64) {
    struct file *f = fd_get((int)oldfd);
    if (f == 0) {
        errno = EBADF;
        return -EBADF;
    }
    if (newfd >= FD_MAX) {
        errno = EBADF;
        return -EBADF;
    }
    if (files[newfd].used) {
        fd_free((int)newfd);
    }
    files[newfd] = *f;
    files[newfd].fd = (int)newfd;
    files[newfd].used = true;
    return (s64)newfd;
}

static s64 sys_nosys(u64 nr, u64, u64, u64, u64, u64) {
    (void)nr;
    errno = ENOSYS;
    return -ENOSYS;
}

/* ------------------------------------------------------------------------- */

struct syscall_entry {
    u32 nr;
    const char *name;
    syscall_fn fn;
};

static struct syscall_entry syscall_table[] = {
    {0, "read", sys_read},
    {1, "write", sys_write},
    {2, "open", sys_open},
#if defined(__x86_64__)
    {3, "close", sys_close},
    {4, "stat", sys_stat},
#else
    /* IA-32 int 0x80 numbering differs for these calls. */
    {3, "read", sys_read},
    {4, "write", sys_write},
    {6, "close", sys_close},
    {252, "exit_group", sys_exit_group},
    {88, "reboot", sys_reboot},
#endif
    {5, "fstat", sys_fstat},
    {7, "poll", sys_nosys},
    {8, "lseek", sys_lseek},
    {9, "mmap", sys_mmap},
    {10, "mprotect", sys_mprotect},
    {11, "munmap", sys_munmap},
    {12, "brk", sys_brk},
    {13, "rt_sigaction", sys_nosys},
    {14, "rt_sigprocmask", sys_nosys},
    {15, "rt_sigreturn", sys_nosys},
    {16, "ioctl", sys_ioctl},
    {19, "readv", sys_readv},
    {20, "writev", sys_writev},
    {21, "access", sys_access},
    {22, "pipe", sys_nosys},
    {35, "nanosleep", sys_nanosleep},
    {32, "dup", sys_dup},
    {33, "dup2", sys_dup2},
    {39, "getpid", sys_getpid},
    {41, "socket", sys_nosys},
    {42, "connect", sys_nosys},
    {43, "accept", sys_nosys},
    {44, "sendto", sys_nosys},
    {45, "recvfrom", sys_nosys},
    {49, "bind", sys_nosys},
    {50, "listen", sys_nosys},
    {56, "clone", sys_nosys},
    {57, "fork", sys_nosys},
    {59, "execve", sys_nosys},
    {60, "exit", sys_exit},
    {61, "wait4", sys_nosys},
    {62, "kill", sys_nosys},
    {63, "uname", sys_uname},
    {72, "fcntl", sys_nosys},
    {78, "getdents", sys_nosys},
    {79, "getcwd", sys_nosys},
    {80, "chdir", sys_nosys},
    {82, "rename", sys_nosys},
    {83, "mkdir", sys_nosys},
    {84, "rmdir", sys_nosys},
    {87, "unlink", sys_nosys},
    {90, "readlink", sys_nosys},
    {96, "gettimeofday", sys_gettimeofday},
    {97, "getrlimit", sys_nosys},
    {102, "getuid", sys_getuid},
    {104, "getgid", sys_getgid},
    {107, "geteuid", sys_geteuid},
    {108, "getegid", sys_getegid},
    {110, "getppid", sys_getppid},
    {127, "arch_prctl", sys_arch_prctl},
    {158, "arch_prctl", sys_arch_prctl},
    {186, "gettid", sys_gettid},
    {201, "time", sys_time},
#if defined(__x86_64__)
    {169, "reboot", sys_reboot},
#endif
    {217, "getdents64", sys_nosys},
    {218, "set_tid_address", sys_set_tid_address},
    {228, "clock_gettime", sys_clock_gettime},
    {231, "exit_group", sys_exit_group},
    {234, "tgkill", sys_nosys},
    {257, "openat", sys_openat},
    {435, "clone3", sys_nosys},
};

#define SYSCALL_TABLE_SIZE (sizeof(syscall_table) / sizeof(syscall_table[0]))

s64 syscall_dispatch(u32 nr, u64 a1, u64 a2, u64 a3, u64 a4, u64 a5, u64 a6) {
    for (size_t i = 0; i < SYSCALL_TABLE_SIZE; i++) {
        if (syscall_table[i].nr == nr) {
            return syscall_table[i].fn(a1, a2, a3, a4, a5, a6);
        }
    }
    errno = ENOSYS;
    return -ENOSYS;
}

/* ------------------------------------------------------------------------- */
/* Entry points                                                              */
/* ------------------------------------------------------------------------- */

void syscall_entry_from_int(void *frame_ptr) {
    struct interrupt_frame *frame = frame_ptr;
    /* int 0x80: eax = nr, ebx, ecx, edx, esi, edi, ebp = args. */
#if defined(__x86_64__)
    u32 nr = (u32)frame->rax;
    u64 ret = syscall_dispatch(nr, frame->rbx, frame->rcx, frame->rdx,
                               frame->rsi, frame->rdi, 0);
    frame->rax = (u64)ret;
#else
    u32 nr = frame->eax;
    u64 ret = syscall_dispatch(nr, frame->ebx, frame->ecx, frame->edx,
                               frame->esi, frame->edi, frame->ebp);
    frame->eax = (u32)ret;
#endif
}

/* Called from syscall_entry.S with a pointer to the argument block. */
s64 syscall_dispatch_frame(u64 *block) {
    if (block == 0) {
        return -ENOSYS;
    }
    return syscall_dispatch((u32)block[7], block[6], block[5], block[4],
                            block[3], block[2], block[1]);
}

void syscall_init(void) {
#if defined(__x86_64__)
    /* Enable the SYSCALL/SYSRET instructions. */
    wrmsr(0xc0000080, rdmsr(0xc0000080) | 1); /* IA32_EFER.SCE */
    /*
     * IA32_STAR: syscall CS = 0x08 (kernel code), kernel SS = 0x10;
     * sysret CS = 0x18 + 16 = 0x28 (user code), user SS = 0x20.
     */
    const u64 star = ((u64)0x18 << 48) | ((u64)0x08 << 32);
    wrmsr(0xc0000081, star);
    wrmsr(0xc0000082, (u64)(uintptr_t)syscall_entry_x64);
    wrmsr(0xc0000084, 0x0000000000000300); /* IA32_FMASK: clear IF and TF */
    printf("syscall: x86-64 SYSCALL/SYSRET enabled\n");
#endif
    /* Standard streams. */
    static struct file in = {0};  in.fd = 0; in.used = true;
    static struct file out = {0}; out.fd = 1; out.used = true;
    static struct file err = {0}; err.fd = 2; err.used = true;
    files[0] = in;
    files[1] = out;
    files[2] = err;
    stdin_file = &files[0];
    stdout_file = &files[1];
    stderr_file = &files[2];
    printf("syscall: %u syscall handlers registered\n",
           (unsigned)(SYSCALL_TABLE_SIZE));
}
