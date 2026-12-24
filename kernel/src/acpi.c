/*
 * ACPI support, built on uACPI (vendor/uACPI).
 *
 * This file implements the uACPI kernel API (see
 * vendor/uACPI/include/uacpi/kernel_api.h) on top of GoOS services:
 * physical mapping, the heap, PCI config space, port I/O and the timer.
 */

#include <compiler.h>
#include <acpi.h>
#include <pci.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <sync/spinlock.h>
#include <arch/x86/cpu.h>
#include <arch/x86/timer.h>
#include <arch/x86/smp.h>
#include <arch/x86/ioapic.h>
#include <arch/x86/interrupt.h>
#include <stdio.h>
#include <string.h>
#include <limine.h>

#include <uacpi/uacpi.h>
#include <uacpi/kernel_api.h>
#include <uacpi/tables.h>
#include <uacpi/acpi.h>

static phys_addr_t rsdp_phys = 0;
static char firmware_model[64];

phys_addr_t acpi_rsdp(void) {
    return rsdp_phys;
}

const char *acpi_firmware_model(void) {
    return firmware_model;
}

/* -------------------------------------------------------------------------
 * uACPI kernel API
 * ---------------------------------------------------------------------- */

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out_rsdp_address) {
    if (rsdp_phys == 0) {
        return UACPI_STATUS_NOT_FOUND;
    }
    *out_rsdp_address = rsdp_phys;
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len) {
    uintptr_t virt = vmm_map_mmio(addr, len);
    if (virt == 0) {
        return UACPI_MAP_FAILED;
    }
    return (void *)virt;
}

void uacpi_kernel_unmap(void *addr, uacpi_size len) {
    if (addr != UACPI_MAP_FAILED) {
        vmm_unmap_mmio((uintptr_t)addr, len);
    }
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *msg) {
    static const char *prefix[] = { "NONE", "FATAL", "ERROR", "WARN", "INFO",
                                    "DEBUG", "TRACE", "SPEW" };
    const char *p = (level < sizeof(prefix) / sizeof(prefix[0])) ? prefix[level] : "?";
    printf("uACPI[%s]: %s\n", p, msg);
}

void *uacpi_kernel_alloc(uacpi_size size) {
    return kmalloc(size);
}

void *uacpi_kernel_alloc_zeroed(uacpi_size size) {
    return kcalloc(1, size);
}

void uacpi_kernel_free(void *mem) {
    kfree(mem);
}

/* PCI config space. */
uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address,
                                          uacpi_handle *out_handle) {
    struct pci_cfg_handle {
        u8 bus, slot, func;
    };
    struct pci_cfg_handle *h = kmalloc(sizeof(*h));
    if (h == 0) {
        return UACPI_STATUS_OUT_OF_MEMORY;
    }
    h->bus = address.bus;
    h->slot = address.device;
    h->func = address.function;
    *out_handle = h;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle) {
    kfree(handle);
}

uacpi_status uacpi_kernel_pci_read8(uacpi_handle handle, uacpi_size offset,
                                    uacpi_u8 *value) {
    struct pci_cfg_handle { u8 bus, slot, func; } *h = handle;
    *value = pci_config_read8(h->bus, h->slot, h->func, (u8)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read16(uacpi_handle handle, uacpi_size offset,
                                     uacpi_u16 *value) {
    struct pci_cfg_handle { u8 bus, slot, func; } *h = handle;
    *value = pci_config_read16(h->bus, h->slot, h->func, (u8)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read32(uacpi_handle handle, uacpi_size offset,
                                     uacpi_u32 *value) {
    struct pci_cfg_handle { u8 bus, slot, func; } *h = handle;
    *value = pci_config_read32(h->bus, h->slot, h->func, (u8)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write8(uacpi_handle handle, uacpi_size offset,
                                     uacpi_u8 value) {
    struct pci_cfg_handle { u8 bus, slot, func; } *h = handle;
    pci_config_write8(h->bus, h->slot, h->func, (u8)offset, value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write16(uacpi_handle handle, uacpi_size offset,
                                      uacpi_u16 value) {
    struct pci_cfg_handle { u8 bus, slot, func; } *h = handle;
    pci_config_write16(h->bus, h->slot, h->func, (u8)offset, value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write32(uacpi_handle handle, uacpi_size offset,
                                      uacpi_u32 value) {
    struct pci_cfg_handle { u8 bus, slot, func; } *h = handle;
    pci_config_write32(h->bus, h->slot, h->func, (u8)offset, value);
    return UACPI_STATUS_OK;
}

/* Port I/O. */
uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len,
                                 uacpi_handle *out_handle) {
    (void)len;
    *out_handle = (uacpi_handle)(uintptr_t)base;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle) {
    (void)handle;
}

#define IO_HANDLE(h) ((u16)(uintptr_t)(h))

uacpi_status uacpi_kernel_io_read8(uacpi_handle handle, uacpi_size offset,
                                   uacpi_u8 *value) {
    *value = inb((u16)(IO_HANDLE(handle) + offset));
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_io_read16(uacpi_handle handle, uacpi_size offset,
                                    uacpi_u16 *value) {
    *value = inw((u16)(IO_HANDLE(handle) + offset));
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_io_read32(uacpi_handle handle, uacpi_size offset,
                                    uacpi_u32 *value) {
    *value = inl((u16)(IO_HANDLE(handle) + offset));
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_io_write8(uacpi_handle handle, uacpi_size offset,
                                    uacpi_u8 value) {
    outb((u16)(IO_HANDLE(handle) + offset), value);
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_io_write16(uacpi_handle handle, uacpi_size offset,
                                     uacpi_u16 value) {
    outw((u16)(IO_HANDLE(handle) + offset), value);
    return UACPI_STATUS_OK;
}
uacpi_status uacpi_kernel_io_write32(uacpi_handle handle, uacpi_size offset,
                                     uacpi_u32 value) {
    outl((u16)(IO_HANDLE(handle) + offset), value);
    return UACPI_STATUS_OK;
}

/* MMIO accessors. */
uacpi_u8 uacpi_kernel_mmio_read8(void *ptr) { return *(volatile uacpi_u8 *)ptr; }
uacpi_u16 uacpi_kernel_mmio_read16(void *ptr) { return *(volatile uacpi_u16 *)ptr; }
uacpi_u32 uacpi_kernel_mmio_read32(void *ptr) { return *(volatile uacpi_u32 *)ptr; }
uacpi_u64 uacpi_kernel_mmio_read64(void *ptr) { return *(volatile uacpi_u64 *)ptr; }
void uacpi_kernel_mmio_write8(void *ptr, uacpi_u8 value) { *(volatile uacpi_u8 *)ptr = value; }
void uacpi_kernel_mmio_write16(void *ptr, uacpi_u16 value) { *(volatile uacpi_u16 *)ptr = value; }
void uacpi_kernel_mmio_write32(void *ptr, uacpi_u32 value) { *(volatile uacpi_u32 *)ptr = value; }
void uacpi_kernel_mmio_write64(void *ptr, uacpi_u64 value) { *(volatile uacpi_u64 *)ptr = value; }

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void) {
    return (uacpi_u64)timer_monotonic_ns();
}

void uacpi_kernel_stall(uacpi_u8 usec) {
    u64 start = rdtsc();
    u64 hz = timer_tsc_hz();
    if (hz == 0) {
        hz = 1000000000ULL;
    }
    u64 ticks = (u64)usec * hz / 1000000ULL;
    while (rdtsc() - start < ticks) {
        go_cpu_relax();
    }
}

void uacpi_kernel_sleep(uacpi_u64 msec) {
    timer_sleep_ms(msec);
}

/* Semaphores. */
struct go_sem {
    volatile u32 count;
    spinlock_t lock;
};

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units) {
    struct go_sem *sem = kmalloc(sizeof(*sem));
    if (sem == 0) {
        return UACPI_NULL;
    }
    sem->count = initial_units;
    spinlock_init(&sem->lock);
    return sem;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle) {
    kfree(handle);
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout) {
    struct go_sem *sem = handle;
    if (sem == 0) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    u64 deadline = 0;
    if (timeout != 0xffff) {
        deadline = timer_monotonic_ns() + (u64)timeout * 1000000ULL;
    }
    for (;;) {
        u32 flags = spinlock_lock(&sem->lock);
        if (sem->count > 0) {
            sem->count--;
            spinlock_unlock(&sem->lock, flags);
            return UACPI_STATUS_OK;
        }
        spinlock_unlock(&sem->lock, flags);
        if (timeout == 0) {
            return UACPI_STATUS_TIMEOUT;
        }
        if (deadline != 0 && timer_monotonic_ns() >= deadline) {
            return UACPI_STATUS_TIMEOUT;
        }
        go_cpu_relax();
    }
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle) {
    struct go_sem *sem = handle;
    if (sem == 0) {
        return;
    }
    u32 flags = spinlock_lock(&sem->lock);
    sem->count++;
    spinlock_unlock(&sem->lock, flags);
}

uacpi_thread_id uacpi_kernel_get_thread_id(void) {
    return (uacpi_thread_id)(uintptr_t)(cpu_id() + 1);
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void) {
    uacpi_interrupt_state state;
#if defined(__x86_64__)
    __asm__ __volatile__("pushfq; pop %0; cli" : "=r"(state) :: "memory");
#else
    __asm__ __volatile__("pushfl; pop %0; cli" : "=r"(state) :: "memory");
#endif
    return state;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state) {
#if defined(__x86_64__)
    __asm__ __volatile__("push %0; popfq" : : "r"(state) : "memory");
#else
    __asm__ __volatile__("push %0; popfl" : : "r"(state) : "memory");
#endif
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *req) {
    (void)req;
    return UACPI_STATUS_OK;
}

struct go_irq_handle {
    u32 gsi;
    uacpi_interrupt_handler handler;
    uacpi_handle ctx;
};

static void uacpi_irq_trampoline(u32 irq, struct interrupt_frame *frame, void *arg) {
    struct go_irq_handle *h = arg;
    (void)irq;
    (void)frame;
    if (h != 0 && h->handler != 0) {
        h->handler(h->ctx);
    }
}

uacpi_status uacpi_kernel_install_interrupt_handler(
    uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle ctx,
    uacpi_handle *out_irq_handle) {
    struct go_irq_handle *h = kmalloc(sizeof(*h));
    if (h == 0) {
        return UACPI_STATUS_OUT_OF_MEMORY;
    }
    h->gsi = irq;
    h->handler = handler;
    h->ctx = ctx;
    u32 gsi = irq_to_gsi(irq);
    if (gsi == 0xffffffff) {
        gsi = irq;
    }
    u32 vector = gsi + IRQ_BASE;
    ioapic_set_gsi(gsi, vector, 0, false, false);
    irq_install(irq, uacpi_irq_trampoline, h);
    ioapic_unmask(gsi);
    if (out_irq_handle != 0) {
        *out_irq_handle = h;
    }
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(
    uacpi_interrupt_handler handler, uacpi_handle irq_handle) {
    (void)handler;
    struct go_irq_handle *h = irq_handle;
    if (h != 0) {
        irq_uninstall(h->gsi);
        ioapic_mask(h->gsi);
        kfree(h);
    }
    return UACPI_STATUS_OK;
}

uacpi_handle uacpi_kernel_create_spinlock(void) {
    spinlock_t *lock = kmalloc(sizeof(*lock));
    if (lock == 0) {
        return UACPI_NULL;
    }
    spinlock_init(lock);
    return lock;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle) {
    kfree(handle);
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle) {
    return (uacpi_cpu_flags)spinlock_lock((spinlock_t *)handle);
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags) {
    spinlock_unlock((spinlock_t *)handle, (u32)flags);
}

uacpi_handle uacpi_kernel_create_work_item(void) {
    return (uacpi_handle)(uintptr_t)1;
}

void uacpi_kernel_free_work_item(uacpi_handle handle) {
    (void)handle;
}

void uacpi_kernel_schedule_work(uacpi_work_type type, uacpi_handle work_item,
                                uacpi_work_handler handler, uacpi_handle ctx) {
    (void)type;
    (void)work_item;
    if (handler != 0) {
        handler(ctx);
    }
}

uacpi_status uacpi_kernel_wait_for_work_completion(void) {
    return UACPI_STATUS_OK;
}

/* -------------------------------------------------------------------------
 * Table helpers
 * ---------------------------------------------------------------------- */

static void acpi_parse_mcfg(void) {
    uacpi_table tbl;
    if (uacpi_table_find_by_signature("MCFG", &tbl) != UACPI_STATUS_OK) {
        printf("acpi: no MCFG table, using PCI type-1 configuration access\n");
        return;
    }
    struct acpi_mcfg *mcfg = (struct acpi_mcfg *)tbl.hdr;
    uacpi_size count = (tbl.hdr->length - sizeof(struct acpi_mcfg))
                     / sizeof(struct acpi_mcfg_allocation);
    for (uacpi_size i = 0; i < count; i++) {
        struct acpi_mcfg_allocation *a = &mcfg->entries[i];
        printf("acpi: MCFG segment %u buses %u-%u at 0x%llx\n", a->segment,
               a->start_bus, a->end_bus, (unsigned long long)a->address);
        pci_set_ecam((phys_addr_t)a->address, a->start_bus, a->end_bus);
    }
}

static void acpi_parse_madt(void) {
    uacpi_table tbl;
    if (uacpi_table_find_by_signature("APIC", &tbl) != UACPI_STATUS_OK) {
        return;
    }
    struct acpi_madt *madt = (struct acpi_madt *)tbl.hdr;
    printf("acpi: MADT flags 0x%x, lapic address 0x%x\n", madt->flags,
           madt->local_interrupt_controller_address);

    uacpi_u8 *ptr = (uacpi_u8 *)madt->entries;
    uacpi_u8 *end = (uacpi_u8 *)madt + madt->hdr.length;
    while (ptr < end) {
        struct acpi_entry_hdr *entry = (struct acpi_entry_hdr *)ptr;
        switch (entry->type) {
        case 0: { /* Local APIC */
            struct acpi_madt_lapic *lapic = (struct acpi_madt_lapic *)entry;
            printf("acpi: MADT lapic id %u flags 0x%x\n", lapic->id, lapic->flags);
            break;
        }
        case 1: { /* I/O APIC */
            struct acpi_madt_ioapic *ioapic = (struct acpi_madt_ioapic *)entry;
            printf("acpi: MADT ioapic id %u gsi base %u\n", ioapic->id,
                   ioapic->gsi_base);
            ioapic_init((phys_addr_t)ioapic->address);
            break;
        }
        case 2: { /* Interrupt source override */
            struct acpi_madt_interrupt_source_override *ov =
                (struct acpi_madt_interrupt_source_override *)entry;
            printf("acpi: MADT override bus %u irq %u -> gsi %u\n", ov->bus,
                   ov->source, ov->gsi);
            gsi_add_override(ov->gsi, ov->source, (ov->flags & ACPI_MADT_POLARITY_MASK) == ACPI_MADT_POLARITY_ACTIVE_LOW,
                             (ov->flags & ACPI_MADT_TRIGGERING_MASK) == ACPI_MADT_TRIGGERING_LEVEL);
            break;
        }
        case 4: { /* NMI source */
            struct acpi_madt_nmi_source *nmi = (struct acpi_madt_nmi_source *)entry;
            printf("acpi: MADT nmi source gsi %u\n", nmi->gsi);
            break;
        }
        case 9: { /* Local x2APIC */
            struct acpi_madt_x2apic *x2 = (struct acpi_madt_x2apic *)entry;
            printf("acpi: MADT x2apic id %u\n", x2->id);
            break;
        }
        default:
            break;
        }
        ptr += entry->length;
    }
}

static void acpi_read_firmware_info(void) {
    uacpi_table tbl;
    if (uacpi_table_find_by_signature("FACP", &tbl) != UACPI_STATUS_OK) {
        return;
    }
    struct acpi_fadt *fadt = (struct acpi_fadt *)tbl.hdr;
    printf("acpi: FADT revision %u, PM profile %u\n", fadt->hdr.revision,
           fadt->preferred_pm_profile);
}

void acpi_init(void *rsdp_response) {
    if (rsdp_response != 0) {
        rsdp_phys = (phys_addr_t)(uintptr_t)((struct limine_rsdp_response *)rsdp_response)->address;
    }
    printf("acpi: RSDP at phys 0x%llx\n", (unsigned long long)rsdp_phys);

    uacpi_status st = uacpi_initialize(0);
    if (st != UACPI_STATUS_OK) {
        printf("acpi: uacpi_initialize failed (%d)\n", (int)st);
        return;
    }
    st = uacpi_namespace_load();
    if (st != UACPI_STATUS_OK) {
        printf("acpi: namespace load failed (%d)\n", (int)st);
        return;
    }
    st = uacpi_namespace_initialize();
    if (st != UACPI_STATUS_OK) {
        printf("acpi: namespace initialize failed (%d)\n", (int)st);
        return;
    }

    snprintf(firmware_model, sizeof(firmware_model), "ACPI");
    acpi_read_firmware_info();
    acpi_parse_mcfg();
    acpi_parse_madt();
    printf("acpi: initialized\n");
}

u32 acpi_madt_gsi_count(void) {
    return gsi_count();
}
