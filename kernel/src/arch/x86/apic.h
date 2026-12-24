/* x86 local APIC (xAPIC / x2APIC). */
#ifndef GOOS_ARCH_X86_APIC_H
#define GOOS_ARCH_X86_APIC_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define APIC_REG_ID          0x20
#define APIC_REG_VERSION     0x30
#define APIC_REG_TPR         0x80
#define APIC_REG_PPR         0xa0
#define APIC_REG_EOI         0xb0
#define APIC_REG_LDR         0xd0
#define APIC_REG_DFR         0xe0
#define APIC_REG_SVR         0xf0
#define APIC_REG_ESR         0x280
#define APIC_REG_ICR         0x300
#define APIC_REG_ICR2        0x310
#define APIC_REG_LVT_TIMER   0x320
#define APIC_REG_LVT_PERF    0x340
#define APIC_REG_LVT_LINT0   0x350
#define APIC_REG_LVT_LINT1   0x360
#define APIC_REG_LVT_ERROR   0x370
#define APIC_REG_TIMER_ICR   0x380
#define APIC_REG_TIMER_CCR   0x390
#define APIC_REG_TIMER_DCR   0x3e0

#define APIC_SVR_ENABLE      (1u << 8)
#define APIC_SVR_SPURIOUS_VECTOR_MASK 0xff

#define ICR_DELIVERY_FIXED   0x0
#define ICR_DELIVERY_LOWPRI  0x1
#define ICR_DELIVERY_SMI     0x2
#define ICR_DELIVERY_NMI     0x4
#define ICR_DELIVERY_INIT    0x5
#define ICR_DELIVERY_SIPI    0x6
#define ICR_LEVEL_ASSERT     (1u << 14)
#define ICR_TRIGGER_LEVEL    (1u << 15)
#define ICR_DEST_SHORTHAND_NONE 0x0
#define ICR_DEST_SHORTHAND_SELF 0x1
#define ICR_DEST_SHORTHAND_ALL 0x2
#define ICR_DEST_SHORTHAND_OTHERS 0x3

#define APIC_BASE_MSR 0x1b
#define APIC_X2APIC_MSR 0x800
#define APIC_BASE_BSP  (1u << 8)
#define APIC_BASE_X2APIC (1u << 10)
#define APIC_BASE_ENABLE (1u << 11)

void apic_init(u32 cpu_id);
void apic_enable(void);
u32  apic_id(void);
void apic_eoi(void);
void apic_send_ipi(u32 dest_apic_id, u32 vector, u32 delivery, bool assert, bool level);
void apic_send_init(u32 dest_apic_id);
void apic_send_sipi(u32 dest_apic_id, u32 vector);
void apic_send_nmi(u32 dest_apic_id);
void apic_timer_set_periodic(u32 vector, u32 divisor, u32 interval);
void apic_timer_stop(void);
u32  apic_timer_calibrate(u64 tsc_hz);
u32  apic_timer_freq(void);
bool apic_is_x2(void);
u32  apic_read(u32 reg);
void apic_write(u32 reg, u32 value);

/* Per-CPU count discovered by SMP. */
extern u32 apic_cpu_count;

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ARCH_X86_APIC_H */
