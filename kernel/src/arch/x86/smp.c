#include <compiler.h>
#include <arch/x86/smp.h>
#include <arch/x86/apic.h>
#include <arch/x86/gdt.h>
#include <arch/x86/interrupt.h>
#include <arch/x86/cpu.h>
#include <arch/x86/timer.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <arch.h>
#include <string.h>
#include <stdio.h>
#include <limine.h>

static struct cpu cpus[MAX_CPUS_GO];
static u32 cpu_count_val = 0;
static u32 apic_to_index[256];
static u32 online_count = 0;

u32 cpu_count(void) {
    return cpu_count_val;
}

u32 cpu_id(void) {
    u32 apic = apic_id() & 0xff;
    if (apic < 256 && apic_to_index[apic] != 0xffffffff) {
        return apic_to_index[apic];
    }
    return 0;
}

u32 cpu_apic_id(void) {
    return apic_id();
}

struct cpu *cpu_this(void) {
    return &cpus[cpu_id()];
}

struct cpu *cpu_get(u32 id) {
    if (id >= cpu_count_val) {
        return 0;
    }
    return &cpus[id];
}

const char *cpu_name(u32 id) {
    static char bufs[64][16];
    char *buf = bufs[id % 64];
    snprintf(buf, sizeof(bufs[0]), "cpu%u", id);
    return buf;
}

static void register_cpu(u32 index, u32 apic_id, bool bsp) {
    if (index >= MAX_CPUS_GO) {
        return;
    }
    cpus[index].id = index;
    cpus[index].apic_id = apic_id;
    cpus[index].present = true;
    cpus[index].online = false;
    cpus[index].bsp = bsp;
    if (apic_id < 256) {
        apic_to_index[apic_id] = index;
    }
    cpu_count_val = index + 1;
}

void smp_init(void *mp_response) {
    for (u32 i = 0; i < 256; i++) {
        apic_to_index[i] = 0xffffffff;
    }
    memset(cpus, 0, sizeof(cpus));
    cpu_count_val = 0;
    online_count = 0;

    if (mp_response == 0) {
        register_cpu(0, apic_id(), true);
        cpus[0].online = true;
        online_count = 1;
        printf("smp: bootloader did not provide an SMP response; 1 CPU\n");
        return;
    }

    struct limine_mp_response *mp = mp_response;
    printf("smp: %llu processors reported by the bootloader\n",
           (unsigned long long)mp->cpu_count);

    for (uint64_t i = 0; i < mp->cpu_count; i++) {
        struct limine_mp_info *info = mp->cpus[i];
        u32 apic = info->lapic_id;
        u32 index = (u32)i;
        bool bsp = (apic == mp->bsp_lapic_id);
        register_cpu(index, apic, bsp);
    }

    /* The BSP is already running. */
    cpus[cpu_id()].online = true;
    online_count = 1;

    /* Release the application processors. */
    for (uint64_t i = 0; i < mp->cpu_count; i++) {
        struct limine_mp_info *info = mp->cpus[i];
        if (info->lapic_id == mp->bsp_lapic_id) {
            continue;
        }
        info->extra_argument = i;
        __atomic_store_n(&info->goto_address, (uintptr_t)ap_entry, __ATOMIC_RELEASE);
    }

    /* Wait for APs to come online. */
    for (int spins = 0; spins < 100000000; spins++) {
        if (online_count >= cpu_count_val) {
            break;
        }
        go_cpu_relax();
    }
    printf("smp: %u CPUs online\n", online_count);
}

void ap_entry(void *info) {
    struct limine_mp_info *mi = info;
    u32 index = (u32)mi->extra_argument;

    /* Set up this CPU's descriptors and local APIC. */
    gdt_init_cpu(index);
    idt_load();
    apic_init(index);

    /* Give the CPU a per-CPU kernel stack. */
    uintptr_t stack = (uintptr_t)kmalloc(KSTACK_SIZE);
    extern void tss_set_rsp0(u32 cpu_id_, uintptr_t rsp0);
    if (stack == 0) {
        /* No stack: nowhere safe to run.  Park this CPU for good. */
        for (;;) {
            __asm__ __volatile__("hlt");
        }
    }
    cpus[index].sched_stack = (void *)stack;
    tss_set_rsp0(index, stack + KSTACK_SIZE);

#if defined(__x86_64__)
    __asm__ __volatile__("mov %0, %%rsp" : : "r"(stack + KSTACK_SIZE));
#else
    __asm__ __volatile__("mov %0, %%esp" : : "r"(stack + KSTACK_SIZE));
#endif

    cpus[index].online = true;
    __atomic_add_fetch(&online_count, 1, __ATOMIC_SEQ_CST);

    go_ap_enter();
}

void go_ap_enter(void) {
    __asm__ __volatile__("sti");
    /* sched_ap_enter parks until sched_init() has run on the BSP,
     * then registers this CPU's idle thread and starts its LAPIC
     * timer.  It never returns. */
    extern void sched_ap_enter(u32 cpu);
    sched_ap_enter(cpu_id());
    for (;;) {
        __asm__ __volatile__("hlt");
    }
}

void smp_broadcast_ipi(u32 vector) {
    for (u32 i = 0; i < cpu_count_val; i++) {
        if (cpus[i].online && !cpus[i].bsp) {
            apic_send_ipi(cpus[i].apic_id, vector, ICR_DELIVERY_FIXED, true, false);
        }
    }
}

void smp_send_ipi(u32 cpu_id_, u32 vector) {
    if (cpu_id_ >= cpu_count_val) {
        return;
    }
    apic_send_ipi(cpus[cpu_id_].apic_id, vector, ICR_DELIVERY_FIXED, true, false);
}
