#include <arch/x86/cpu.h>
#include <arch/x86/gdt.h>
#include <string.h>

struct gdt_ptr {
    u16 limit;
    uintptr_t base;
} GOPACKED;

/* Per-CPU GDT: 6 fixed entries + 2 for the 64-bit TSS (1 for 32-bit). */
#if defined(__x86_64__)
#   define TSS_DESC_WORDS 2
#else
#   define TSS_DESC_WORDS 1
#endif
#define GDT_SLOTS (GOOS_GDT_ENTRIES + TSS_DESC_WORDS)

static u64 gdt_tables[MAX_CPUS][GDT_SLOTS] GOALIGN(16);
static struct gdt_ptr gdtrs[MAX_CPUS];
static tss_t tss_tables[MAX_CPUS] GOALIGN(4096);

static void gdt_set_entry(u64 *table, int index, u32 base, u32 limit,
                          u8 access, u8 gran) {
    u64 desc = 0;
    desc |= (u64)(limit & 0xffff) << 0;
    desc |= (u64)(base & 0xffff) << 16;
    desc |= (u64)((base >> 16) & 0xff) << 32;
    desc |= (u64)(access & 0xff) << 40;
    desc |= (u64)((limit >> 16) & 0x0f) << 48;
    desc |= (u64)(gran & 0xf) << 52;
    desc |= (u64)((base >> 24) & 0xff) << 56;
    table[index] = desc;
}

static void gdt_set_tss(u64 *table, int index, const tss_t *tss) {
    uintptr_t base = (uintptr_t)tss;
    u32 limit = sizeof(tss_t) - 1;
#if defined(__x86_64__)
    /* 64-bit TSS: two consecutive descriptors. */
    u64 low = 0;
    low |= (u64)(limit & 0xffff) << 0;
    low |= (u64)(base & 0xffffff) << 16;
    low |= (u64)0x89 << 40;            /* present, type 9 (available 64-bit TSS) */
    low |= (u64)((limit >> 16) & 0xf) << 48;
    low |= (u64)0x00 << 52;            /* granularity 0 */
    low |= (u64)((base >> 24) & 0xff) << 56;
    u64 high = (u64)(base >> 32) & 0xffffffff;
    table[index] = low;
    table[index + 1] = high;
#else
    u64 desc = 0;
    desc |= (u64)(limit & 0xffff) << 0;
    desc |= (u64)(base & 0xffffff) << 16;
    desc |= (u64)0x89 << 40;           /* present, type 9 */
    desc |= (u64)((limit >> 16) & 0xf) << 48;
    desc |= (u64)((base >> 24) & 0xff) << 56;
    table[index] = desc;
#endif
}

static void gdt_build(u32 cpu_id) {
    u64 *table = gdt_tables[cpu_id];
    memset(table, 0, sizeof(u64) * GDT_SLOTS);

    gdt_set_entry(table, 0, 0, 0, 0, 0);
    /* Kernel code: present, ring 0, code, execute/read, 64-bit/32-bit. */
    gdt_set_entry(table, 1, 0, 0xfffff, 0x9a, 0xa);
    /* Kernel data. */
    gdt_set_entry(table, 2, 0, 0xfffff, 0x92, 0xc);
    /* User code, ring 3. */
#if defined(__x86_64__)
    gdt_set_entry(table, 3, 0, 0xfffff, 0xfa, 0xa);
#else
    gdt_set_entry(table, 3, 0, 0xfffff, 0xfa, 0xc);
#endif
    /* User data, ring 3. */
    gdt_set_entry(table, 4, 0, 0xfffff, 0xf2, 0xc);
    /* User code 64-bit, ring 3 (x86_64 only). */
#if defined(__x86_64__)
    gdt_set_entry(table, 5, 0, 0xfffff, 0xfa, 0xa);
#else
    gdt_set_entry(table, 5, 0, 0, 0, 0);
#endif
    /* TSS. */
    gdt_set_tss(table, GOOS_GDT_ENTRIES, &tss_tables[cpu_id]);

    gdtrs[cpu_id].limit = (u16)(sizeof(u64) * GDT_SLOTS - 1);
    gdtrs[cpu_id].base = (uintptr_t)table;
}

void gdt_load(u32 cpu_id) {
    struct gdt_ptr *p = &gdtrs[cpu_id];
    __asm__ __volatile__("lgdt %0" : : "m"(*p));
    /* Reload segment registers. */
    __asm__ __volatile__(
        "movw %0, %%ds\n"
        "movw %0, %%es\n"
        "movw %0, %%fs\n"
        "movw %0, %%gs\n"
        "movw %0, %%ss\n"
        :
        : "r"((u16)GDT_KDATA_SEL));
    /* Far return to reload CS. */
    __asm__ __volatile__(
#if defined(__x86_64__)
        "pushq %0\n"
        "leaq 1f(%%rip), %%rax\n"
        "pushq %%rax\n"
        "lretq\n"
        "1:\n"
#else
        "pushl %0\n"
        "call 1f\n"
        "1:\n"
        "addl $4, %%esp\n"
#endif
        :
        : "r"((uintptr_t)GDT_KCODE_SEL)
        : "rax", "memory");
}

void gdt_init_cpu(u32 cpu_id) {
    if (cpu_id >= MAX_CPUS) {
        cpu_id = 0;
    }
    memset(&tss_tables[cpu_id], 0, sizeof(tss_t));
    gdt_build(cpu_id);
    gdt_load(cpu_id);
}

void gdt_init(void) {
    gdt_init_cpu(0);
    /* Load the TSS for the BSP. */
    __asm__ __volatile__("ltr %0" : : "r"((u16)tss_selector(0)));

#if defined(__x86_64__)
    /*
     * Enable SSE for the compiler-generated float code (x86-64 ABI returns
     * floats in XMM registers).  CR0.EM=0, CR0.MP=1, CR4.OSFXSR, CR4.OSXMMEXCPT.
     */
    uintptr_t cr0 = read_cr0();
    cr0 &= ~(1u << 2);  /* EM */
    cr0 |= (1u << 1);   /* MP */
    write_cr0(cr0);
    uintptr_t cr4 = read_cr4();
    cr4 |= (1u << 9) | (1u << 10);
    write_cr4(cr4);
#endif
}

void tss_set_rsp0(u32 cpu_id, uintptr_t rsp0) {
    if (cpu_id >= MAX_CPUS) {
        return;
    }
#if defined(__x86_64__)
    tss_tables[cpu_id].rsp0 = rsp0;
#else
    tss_tables[cpu_id].esp0 = (u32)rsp0;
#endif
}

tss_t *tss_get(u32 cpu_id) {
    if (cpu_id >= MAX_CPUS) {
        cpu_id = 0;
    }
    return &tss_tables[cpu_id];
}

u32 tss_selector(u32 cpu_id) {
    if (cpu_id >= MAX_CPUS) {
        cpu_id = 0;
    }
    return GDT_TSS_BASE + cpu_id * TSS_DESC_WORDS * 8;
}
