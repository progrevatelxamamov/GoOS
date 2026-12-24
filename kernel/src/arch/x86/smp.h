/* SMP / per-CPU state. */
#ifndef GOOS_ARCH_X86_SMP_H
#define GOOS_ARCH_X86_SMP_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MAX_CPUS_GO 256

struct cpu {
    u32 id;
    u32 apic_id;
    bool present;
    bool online;
    bool bsp;
    u64 tsc_hz;
    void *sched_stack;
};

void smp_init(void *mp_response);
u32  cpu_count(void);
u32  cpu_id(void);
u32  cpu_apic_id(void);
struct cpu *cpu_this(void);
struct cpu *cpu_get(u32 id);
const char *cpu_name(u32 id);

void smp_broadcast_ipi(u32 vector);
void smp_send_ipi(u32 cpu_id_, u32 vector);

/* Entry point written into limine_mp_info->goto_address. */
void ap_entry(void *info);
void go_ap_enter(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ARCH_X86_SMP_H */
