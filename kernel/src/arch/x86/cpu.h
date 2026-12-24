/* x86 CPU helpers, shared by the x86_64 and IA-32 profiles. */
#ifndef GOOS_ARCH_X86_CPU_H
#define GOOS_ARCH_X86_CPU_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Port I/O. */
GOINLINE void outb(u16 port, u8 val) {
    __asm__ __volatile__("outb %0, %1" : : "a"(val), "Nd"(port));
}
GOINLINE void outw(u16 port, u16 val) {
    __asm__ __volatile__("outw %0, %1" : : "a"(val), "Nd"(port));
}
GOINLINE void outl(u16 port, u32 val) {
    __asm__ __volatile__("outl %0, %1" : : "a"(val), "Nd"(port));
}
GOINLINE u8 inb(u16 port) {
    u8 val;
    __asm__ __volatile__("inb %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}
GOINLINE u16 inw(u16 port) {
    u16 val;
    __asm__ __volatile__("inw %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}
GOINLINE u32 inl(u16 port) {
    u32 val;
    __asm__ __volatile__("inl %1, %0" : "=a"(val) : "Nd"(port));
    return val;
}
GOINLINE void io_wait(void) {
    outb(0x80, 0);
}

/* Interrupt control. */
GOINLINE void cli(void) { __asm__ __volatile__("cli" ::: "memory"); }
GOINLINE void sti(void) { __asm__ __volatile__("sti" ::: "memory"); }
GOINLINE bool irqs_enabled(void) {
    uintptr_t flags;
#if defined(__x86_64__)
    __asm__ __volatile__("pushfq; pop %0" : "=r"(flags));
#else
    __asm__ __volatile__("pushfl; pop %0" : "=r"(flags));
#endif
    return (flags & (1u << 9)) != 0;
}

/* MSRs. */
GOINLINE u64 rdmsr(u32 msr) {
    u32 lo, hi;
    __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi) : "c"(msr));
    return ((u64)hi << 32) | lo;
}
GOINLINE void wrmsr(u32 msr, u64 value) {
    u32 lo = (u32)value, hi = (u32)(value >> 32);
    __asm__ __volatile__("wrmsr" : : "a"(lo), "d"(hi), "c"(msr));
}

/* Control registers. */
GOINLINE uintptr_t read_cr0(void) {
    uintptr_t v;
    __asm__ __volatile__("mov %%cr0, %0" : "=r"(v));
    return v;
}
GOINLINE uintptr_t read_cr2(void) {
    uintptr_t v;
    __asm__ __volatile__("mov %%cr2, %0" : "=r"(v));
    return v;
}
GOINLINE uintptr_t read_cr3(void) {
    uintptr_t v;
    __asm__ __volatile__("mov %%cr3, %0" : "=r"(v));
    return v;
}
GOINLINE void write_cr0(uintptr_t v) {
    __asm__ __volatile__("mov %0, %%cr0" : : "r"(v));
}
GOINLINE uintptr_t read_cr4(void) {
    uintptr_t v;
    __asm__ __volatile__("mov %%cr4, %0" : "=r"(v));
    return v;
}
GOINLINE void write_cr4(uintptr_t v) {
    __asm__ __volatile__("mov %0, %%cr4" : : "r"(v));
}
GOINLINE void write_cr3(uintptr_t v) {
    __asm__ __volatile__("mov %0, %%cr3" : : "r"(v));
}

GOINLINE void invlpg(uintptr_t addr) {
    __asm__ __volatile__("invlpg (%0)" : : "r"(addr) : "memory");
}
GOINLINE void invlpg_all(void) {
    write_cr3(read_cr3());
}
GOINLINE void wbinvd(void) {
    __asm__ __volatile__("wbinvd" ::: "memory");
}
GOINLINE void cpuid(u32 leaf, u32 subleaf, u32 *eax, u32 *ebx, u32 *ecx, u32 *edx) {
    __asm__ __volatile__("cpuid"
                         : "=a"(*eax), "=b"(*ebx), "=c"(*ecx), "=d"(*edx)
                         : "a"(leaf), "c"(subleaf));
}
GOINLINE u64 rdtsc(void) {
    u32 lo, hi;
    __asm__ __volatile__("rdtsc" : "=a"(lo), "=d"(hi));
    return ((u64)hi << 32) | lo;
}
GOINLINE void fence(void) {
    __asm__ __volatile__("mfence" ::: "memory");
}

/* Read the CPU's physical-address width. */
u8 cpu_phys_bits(void);

/* Model information. */
typedef struct cpu_info {
    u32 vendor[3];
    u32 family;
    u32 model;
    u32 stepping;
    u32 max_leaf;
    bool has_apic;
    bool has_x2apic;
    bool has_msr;
    bool has_pat;
    char brand[49];
} cpu_info_t;

void cpu_detect(cpu_info_t *out);
const char *cpu_vendor_string(const cpu_info_t *info);

/* Flush the whole TLB. */
GOINLINE void tlb_flush_all(void) {
    uintptr_t cr3 = read_cr3();
    write_cr3(cr3);
}

/* Flush a single page, including on other CPUs (best effort). */
void tlb_flush_page(uintptr_t virt);

/* Halt forever (used by panic). */
GONORETURN void cpu_halt_forever(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ARCH_X86_CPU_H */
