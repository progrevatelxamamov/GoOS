/* x86 GDT / TSS management. */
#ifndef GOOS_ARCH_X86_GDT_H
#define GOOS_ARCH_X86_GDT_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GOOS_GDT_ENTRIES 8

/* Selector values. */
#define GDT_NULL        0x00
#define GDT_KCODE       0x08
#define GDT_KDATA       0x10
#define GDT_UCODE32     0x18
#define GDT_UDATA       0x20
#define GDT_UCODE64     0x28
#define GDT_TSS_BASE    0x30

#define GDT_SELECTOR(rpl, index) (((index) << 3) | (rpl))
#define GDT_KCODE_SEL   GDT_SELECTOR(0, 1)
#define GDT_KDATA_SEL   GDT_SELECTOR(0, 2)
#define GDT_UCODE32_SEL GDT_SELECTOR(3, 3)
#define GDT_UDATA_SEL   GDT_SELECTOR(3, 4)
#define GDT_UCODE64_SEL GDT_SELECTOR(3, 5)

#define MAX_CPUS 256

typedef struct tss {
#if defined(__x86_64__)
    u32 reserved0;
    u64 rsp0;
    u64 rsp1;
    u64 rsp2;
    u64 reserved1;
    u64 ist1;
    u64 ist2;
    u64 ist3;
    u64 ist4;
    u64 ist5;
    u64 ist6;
    u64 ist7;
    u64 reserved2;
    u16 reserved3;
    u16 iomap_base;
#else
    u16 link;
    u16 reserved0;
    u32 esp0;
    u16 ss0;
    u16 reserved1;
    u32 esp1;
    u16 ss1;
    u16 reserved2;
    u32 esp2;
    u16 ss2;
    u16 reserved3;
    u32 cr3;
    u32 eip;
    u32 eflags;
    u32 eax;
    u32 ecx;
    u32 edx;
    u32 ebx;
    u32 esp;
    u32 ebp;
    u32 esi;
    u32 edi;
    u16 es;
    u16 reserved4;
    u16 cs;
    u16 reserved5;
    u16 ss;
    u16 reserved6;
    u16 ds;
    u16 reserved7;
    u16 fs;
    u16 reserved8;
    u16 gs;
    u16 reserved9;
    u16 ldtr;
    u16 reserved10;
    u16 flags;
    u16 iomap_base;
#endif
} GOPACKED tss_t;

void gdt_init(void);
void gdt_init_cpu(u32 cpu_id);
void gdt_load(u32 cpu_id);
void tss_set_rsp0(u32 cpu_id, uintptr_t rsp0);
tss_t *tss_get(u32 cpu_id);
u32 tss_selector(u32 cpu_id);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ARCH_X86_GDT_H */
