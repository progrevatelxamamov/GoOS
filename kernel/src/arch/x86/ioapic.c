#include <arch/x86/ioapic.h>
#include <arch/x86/apic.h>
#include <arch/x86/interrupt.h>
#include <arch/x86/cpu.h>
#include <mm/vmm.h>
#include <arch.h>
#include <string.h>
#include <stdio.h>

#define PIC_MASTER_CMD  0x20
#define PIC_MASTER_DATA 0x21
#define PIC_SLAVE_CMD   0xa0
#define PIC_SLAVE_DATA  0xa1
#define PIC_EOI         0x20

#define ICW1_ICW4       0x01
#define ICW1_SINGLE     0x02
#define ICW1_INTERVAL4  0x04
#define ICW1_LEVEL      0x08
#define ICW1_INIT       0x10
#define ICW4_8086       0x01

void pic_init(void) {
    outb(PIC_MASTER_CMD, ICW1_INIT | ICW1_ICW4);
    io_wait();
    outb(PIC_SLAVE_CMD, ICW1_INIT | ICW1_ICW4);
    io_wait();
    outb(PIC_MASTER_DATA, 0x20);
    io_wait();
    outb(PIC_SLAVE_DATA, 0x28);
    io_wait();
    outb(PIC_MASTER_DATA, 4);
    io_wait();
    outb(PIC_SLAVE_DATA, 2);
    io_wait();
    outb(PIC_MASTER_DATA, ICW4_8086);
    io_wait();
    outb(PIC_SLAVE_DATA, ICW4_8086);
    io_wait();
    outb(PIC_MASTER_DATA, 0xff);
    outb(PIC_SLAVE_DATA, 0xff);
}

void pic_disable(void) {
    outb(PIC_MASTER_DATA, 0xff);
    outb(PIC_SLAVE_DATA, 0xff);
}

/* ------------------------------------------------------------------------- */

static volatile u32 *ioapic_regs = 0;
static u32 ioapic_id_val = 0;
static u32 ioapic_max_gsi_val = 0;

#define IOAPIC_REG_ID      0x00
#define IOAPIC_REG_VERSION 0x01
#define IOAPIC_REG_REDTBL  0x10

u32 ioapic_read(u32 reg) {
    if (ioapic_regs == 0) {
        return 0;
    }
    ioapic_regs[0] = reg;
    fence();
    return ioapic_regs[4];
}

void ioapic_write(u32 reg, u32 value) {
    if (ioapic_regs == 0) {
        return;
    }
    ioapic_regs[0] = reg;
    fence();
    ioapic_regs[4] = value;
}

void ioapic_init(phys_addr_t base) {
    if (base == 0) {
        base = IOAPIC_BASE;
    }
    ioapic_regs = (volatile u32 *)vmm_map_mmio(base, PAGE_SIZE);
    if (ioapic_regs == 0) {
        return;
    }
    ioapic_id_val = (ioapic_read(IOAPIC_REG_ID) >> 24) & 0xf;
    u32 ver = ioapic_read(IOAPIC_REG_VERSION);
    ioapic_max_gsi_val = (ver >> 16) & 0xff;
    printf("ioapic: id=%u max_gsi=%u\n", ioapic_id_val, ioapic_max_gsi_val);
    ioapic_mask_all();
}

u32 ioapic_max_gsi(void) {
    return ioapic_max_gsi_val;
}

void ioapic_mask_all(void) {
    for (u32 gsi = 0; gsi <= ioapic_max_gsi_val; gsi++) {
        ioapic_mask(gsi);
    }
}

void ioapic_mask(u32 gsi) {
    if (ioapic_regs == 0) {
        return;
    }
    ioapic_write(IOAPIC_REG_REDTBL + gsi * 2, 0x00010000);
}

void ioapic_unmask(u32 gsi) {
    if (ioapic_regs == 0) {
        return;
    }
    u32 low = gsi + IRQ_BASE;
    ioapic_write(IOAPIC_REG_REDTBL + gsi * 2, low & 0xffffff);
    ioapic_write(IOAPIC_REG_REDTBL + gsi * 2 + 1, 0);
}

void ioapic_set_gsi(u32 gsi, u32 vector, u32 dest_apic_id, bool low, bool level) {
    if (ioapic_regs == 0) {
        return;
    }
    u64 entry = (u64)vector;
    if (low) {
        entry |= (1ULL << 13); /* active low */
    }
    if (level) {
        entry |= (1ULL << 15);
    }
    entry |= ((u64)(dest_apic_id & 0xf) << 56);
    ioapic_write(IOAPIC_REG_REDTBL + gsi * 2, (u32)entry);
    ioapic_write(IOAPIC_REG_REDTBL + gsi * 2 + 1, (u32)(entry >> 32));
}

/* ------------------------------------------------------------------------- */
/* GSI <-> IRQ routing                                                       */
/* ------------------------------------------------------------------------- */

#define MAX_GSI 256

static u32 gsi_irq_map[MAX_GSI];
static u32 irq_gsi_map[MAX_GSI];
static bool gsi_active[MAX_GSI];
static u32 gsi_count_val = 24;

static bool routing_ready = false;

static void build_identity_routing(void) {
    for (u32 i = 0; i < MAX_GSI; i++) {
        gsi_irq_map[i] = i;
        irq_gsi_map[i] = i;
        gsi_active[i] = false;
    }
    gsi_count_val = 24;
    routing_ready = true;
}

u32 gsi_to_irq(u32 gsi) {
    if (!routing_ready) {
        build_identity_routing();
    }
    if (gsi >= MAX_GSI) {
        return 0xffffffff;
    }
    return gsi_irq_map[gsi];
}

u32 irq_to_gsi(u32 irq) {
    if (!routing_ready) {
        build_identity_routing();
    }
    if (irq >= MAX_GSI) {
        return 0xffffffff;
    }
    return irq_gsi_map[irq];
}

u32 gsi_count(void) {
    return gsi_count_val;
}

void gsi_add_override(u32 gsi, u32 irq, bool low, bool level) {
    (void)low;
    (void)level;
    if (gsi >= MAX_GSI || irq >= MAX_GSI) {
        return;
    }
    gsi_irq_map[gsi] = irq;
    irq_gsi_map[irq] = gsi;
    gsi_active[gsi] = true;
    if (gsi + 1 > gsi_count_val) {
        gsi_count_val = gsi + 1;
    }
}

/* Called by the ACPI MADT parser. */
void ioapic_register_gsi(u32 gsi) {
    if (gsi < MAX_GSI) {
        gsi_active[gsi] = true;
        if (gsi + 1 > gsi_count_val) {
            gsi_count_val = gsi + 1;
        }
    }
}

/* ------------------------------------------------------------------------- */
/* IRQ dispatch                                                              */
/* ------------------------------------------------------------------------- */

struct irq_handler_entry {
    irq_handler_t handler;
    void *arg;
    bool used;
};

static struct irq_handler_entry irq_handlers[IRQ_COUNT];
static u32 irq_mask_bits[IRQ_COUNT / 32 + 1];

static u32 msix_vector_next = 0x40;

int irq_alloc_vector(void) {
    u32 v = __atomic_add_fetch(&msix_vector_next, 1u, __ATOMIC_SEQ_CST) - 1u;
    if (v >= 0x80u) {
        return -1;
    }
    return (int)v;
}

int irq_install(u32 irq, irq_handler_t handler, void *arg) {
    if (irq >= IRQ_COUNT) {
        return -1;
    }
    irq_handlers[irq].handler = handler;
    irq_handlers[irq].arg = arg;
    irq_handlers[irq].used = true;
    return 0;
}

void irq_uninstall(u32 irq) {
    if (irq >= IRQ_COUNT) {
        return;
    }
    irq_handlers[irq].used = false;
    irq_handlers[irq].handler = 0;
    irq_handlers[irq].arg = 0;
}

void irq_dispatch(u32 irq, void *frame) {
    if (irq < IRQ_COUNT && irq_handlers[irq].used) {
        irq_handlers[irq].handler(irq, (struct interrupt_frame *)frame,
                                  irq_handlers[irq].arg);
    }
}

void irq_ack(u32 irq) {
    (void)irq;
    apic_eoi();
}
