/* GoOS architecture abstraction. */
#ifndef GOOS_ARCH_H
#define GOOS_ARCH_H

#include <base.h>

#if defined(__x86_64__)
#   define ARCH_X86_64 1
#   define ARCH_BITS 64
#   define ARCH_NAME  "x86_64"
#   define KERNEL_LINK_BASE 0xffffffff80000000ULL
#   define PAGE_SHIFT 12
#   define PAGE_SIZE  4096
#   define PAGE_MASK  (~(PAGE_SIZE - 1))
#   define HUGE_PAGE_SIZE (2 * 1024 * 1024)
#   define GIGABYTE     (1ULL << 30)
#   define KHEAP_BASE   0xffff800000000000ULL
#   define KHEAP_SIZE   0x0000008000000000ULL /* 32 GiB */
#   define KSTACK_SIZE  0x40000
#elif defined(__i386__)
#   define ARCH_IA32 1
#   define ARCH_BITS 32
#   define ARCH_NAME  "ia32"
#   define KERNEL_LINK_BASE 0x100000UL
#   define PAGE_SHIFT 12
#   define PAGE_SIZE  4096
#   define PAGE_MASK  (~(PAGE_SIZE - 1))
#   define HUGE_PAGE_SIZE (4 * 1024 * 1024)
#   define GIGABYTE     (1ULL << 30)
#   define KHEAP_BASE   0x90000000UL /* below the IA-32 HHDM at 0xC0000000 */
#   define KHEAP_SIZE   0x20000000UL /* 512 MiB */
#   define KSTACK_SIZE  0x10000
#else
#   error "Unsupported architecture"
#endif

#endif /* GOOS_ARCH_H */
