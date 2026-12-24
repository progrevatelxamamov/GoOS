/* x86 I/O APIC and legacy PIC. */
#ifndef GOOS_ARCH_X86_IOAPIC_H
#define GOOS_ARCH_X86_IOAPIC_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define IOAPIC_BASE 0xfec00000UL

void pic_init(void);
void pic_disable(void);

void ioapic_init(phys_addr_t base);
void ioapic_set_gsi(u32 gsi, u32 vector, u32 dest_apic_id, bool low, bool level);
void ioapic_mask(u32 gsi);
void ioapic_unmask(u32 gsi);
void ioapic_mask_all(void);
u32  ioapic_max_gsi(void);
u32  ioapic_read(u32 reg);
void ioapic_write(u32 reg, u32 value);

/* GSI -> IRQ routing (from ACPI MADT if available). */
u32  gsi_to_irq(u32 gsi);
u32  irq_to_gsi(u32 irq);
u32  gsi_count(void);
void gsi_add_override(u32 gsi, u32 irq, bool low, bool level);

void irq_dispatch(u32 irq, void *frame);
void irq_ack(u32 irq);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ARCH_X86_IOAPIC_H */
