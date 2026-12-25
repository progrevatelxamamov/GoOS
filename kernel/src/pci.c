#include <arch/x86/cpu.h>
#include <arch/x86/apic.h>
#include <arch/x86/interrupt.h>
#include <pci.h>
#include <driver.h>
#include <mm/vmm.h>
#include <string.h>
#include <stdio.h>

#define PCI_CONFIG_ADDR 0xcf8
#define PCI_CONFIG_DATA 0xcfc

static struct pci_device devices[PCI_MAX_DEVICES];
static u32 device_count;
static struct pci_device *device_list_head;
static struct pci_driver *driver_list;

static phys_addr_t ecam_base;
static u8 ecam_start_bus, ecam_end_bus;
static bool ecam_active;

void pci_set_ecam(phys_addr_t base, u8 start_bus, u8 end_bus) {
    ecam_base = base;
    ecam_start_bus = start_bus;
    ecam_end_bus = end_bus;
    ecam_active = true;
}

bool pci_ecam_active(void) {
    return ecam_active;
}

static u32 ecam_read(u8 bus, u8 slot, u8 func, u8 offset) {
    u64 addr = ecam_base
             + ((u64)(bus - ecam_start_bus) << 20)
             + ((u64)slot << 15)
             + ((u64)func << 12)
             + offset;
    return *(volatile u32 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)addr);
}

static void ecam_write(u8 bus, u8 slot, u8 func, u8 offset, u32 value) {
    u64 addr = ecam_base
             + ((u64)(bus - ecam_start_bus) << 20)
             + ((u64)slot << 15)
             + ((u64)func << 12)
             + offset;
    *(volatile u32 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)addr) = value;
}

static void type1_write(u8 bus, u8 slot, u8 func, u8 offset, u32 value) {
    u32 addr = (u32)(0x80000000u
                     | ((u32)bus << 16)
                     | ((u32)slot << 11)
                     | ((u32)func << 8)
                     | ((u32)offset & 0xfc));
    outl(PCI_CONFIG_ADDR, addr);
    outl(PCI_CONFIG_DATA, value);
}

static u32 type1_read(u8 bus, u8 slot, u8 func, u8 offset) {
    u32 addr = (u32)(0x80000000u
                     | ((u32)bus << 16)
                     | ((u32)slot << 11)
                     | ((u32)func << 8)
                     | ((u32)offset & 0xfc));
    outl(PCI_CONFIG_ADDR, addr);
    return inl(PCI_CONFIG_DATA);
}

u32 pci_config_read32(u8 bus, u8 slot, u8 func, u8 offset) {
    if (ecam_active && bus >= ecam_start_bus && bus <= ecam_end_bus) {
        return ecam_read(bus, slot, func, offset);
    }
    return type1_read(bus, slot, func, offset);
}

void pci_config_write32(u8 bus, u8 slot, u8 func, u8 offset, u32 value) {
    if (ecam_active && bus >= ecam_start_bus && bus <= ecam_end_bus) {
        ecam_write(bus, slot, func, offset, value);
        return;
    }
    type1_write(bus, slot, func, offset, value);
}

u16 pci_config_read16(u8 bus, u8 slot, u8 func, u8 offset) {
    u32 v = pci_config_read32(bus, slot, func, (u8)(offset & ~3));
    return (u16)((v >> ((offset & 3) * 8)) & 0xffff);
}

u8 pci_config_read8(u8 bus, u8 slot, u8 func, u8 offset) {
    u32 v = pci_config_read32(bus, slot, func, (u8)(offset & ~3));
    return (u8)((v >> ((offset & 3) * 8)) & 0xff);
}

void pci_config_write16(u8 bus, u8 slot, u8 func, u8 offset, u16 value) {
    u32 v = pci_config_read32(bus, slot, func, (u8)(offset & ~3));
    int shift = (offset & 3) * 8;
    v &= ~(0xffffu << shift);
    v |= (u32)value << shift;
    pci_config_write32(bus, slot, func, (u8)(offset & ~3), v);
}

void pci_config_write8(u8 bus, u8 slot, u8 func, u8 offset, u8 value) {
    u32 v = pci_config_read32(bus, slot, func, (u8)(offset & ~3));
    int shift = (offset & 3) * 8;
    v &= ~(0xffu << shift);
    v |= (u32)value << shift;
    pci_config_write32(bus, slot, func, (u8)(offset & ~3), v);
}

void pci_enable_bus_master(struct pci_device *dev) {
    u16 cmd = pci_config_read16(dev->bus, dev->slot, dev->func, 0x04);
    cmd |= (1u << 2);
    pci_config_write16(dev->bus, dev->slot, dev->func, 0x04, cmd);
}

void pci_enable_memory(struct pci_device *dev) {
    u16 cmd = pci_config_read16(dev->bus, dev->slot, dev->func, 0x04);
    cmd |= (1u << 1);
    pci_config_write16(dev->bus, dev->slot, dev->func, 0x04, cmd);
}

void pci_enable_io(struct pci_device *dev) {
    u16 cmd = pci_config_read16(dev->bus, dev->slot, dev->func, 0x04);
    cmd |= (1u << 0);
    pci_config_write16(dev->bus, dev->slot, dev->func, 0x04, cmd);
}

void pci_disable_interrupts(struct pci_device *dev) {
    u16 cmd = pci_config_read16(dev->bus, dev->slot, dev->func, 0x04);
    cmd |= (1u << 10);
    pci_config_write16(dev->bus, dev->slot, dev->func, 0x04, cmd);
}

void pci_read_bars(struct pci_device *dev) {
    int max = (dev->header_type & 0x7f) == 0 ? 6 : 2;
    for (int i = 0; i < max; i++) {
        u32 bar = pci_config_read32(dev->bus, dev->slot, dev->func, 0x10 + i * 4);
        dev->bar[i] = bar;
        if (bar & 1) {
            dev->bar_io[i] = true;
            dev->bar[i] &= ~0x3u;
        } else {
            dev->bar_io[i] = false;
            dev->bar[i] &= ~0xfu;
        }
    }
}

uintptr_t pci_bar_phys(struct pci_device *dev, int index) {
    if (index < 0 || index >= 6) {
        return 0;
    }
    return dev->bar[index];
}

/* ------------------------------------------------------------------ */
/* MSI-X / MSI                                                         */
/* ------------------------------------------------------------------ */

struct msix_entry {
    u32 addr_lo;
    u32 addr_hi;
    u32 data;
    u32 ctrl;
};

/* Interrupt message for entry: fixed delivery, physical dest, edge
 * trigger (APIC message-data format). */
static void msix_entry_pack(struct msix_entry *e, u32 vector, u32 dest_apic,
                            bool masked) {
    e->addr_lo = 0xfee00000u | ((dest_apic & 0xffu) << 12);
    e->addr_hi = 0;
    e->data = vector & 0xffu;
    e->ctrl = masked ? 1u : 0u;
}

/* Physical address of an MMIO BAR (64-bit aware). */
static uintptr_t pci_bar_phys64(struct pci_device *dev, int index) {
    if (index < 0 || index >= 6) {
        return 0;
    }
    u32 lo = pci_config_read32(dev->bus, dev->slot, dev->func,
                               (u8)(0x10 + index * 4));
    if ((lo & 1u) == 0 && ((lo >> 1) & 3u) == 2u) {
        u32 hi = pci_config_read32(dev->bus, dev->slot, dev->func,
                                   (u8)(0x14 + index * 4));
        return ((uintptr_t)hi << 32) | (uintptr_t)(lo & ~0xfu);
    }
    return (uintptr_t)(lo & ~0xfu);
}

int pci_msix_enable(struct pci_device *dev, u32 want, u32 *vectors_out,
                    u32 *nvec_out) {
    *nvec_out = 0;
    if (!dev->msix_cap || want == 0) {
        return -1;
    }
    u16 cap = dev->msix_cap_offset;
    u16 ctrl = pci_config_read16(dev->bus, dev->slot, dev->func, (u8)(cap + 2));
    u32 table_size = (u32)(ctrl & 0x7ffu) + 1u;
    u32 n = want < table_size ? want : table_size;
    if (n > 16u) {
        n = 16u;
    }
    u32 tbl = pci_config_read32(dev->bus, dev->slot, dev->func, (u8)(cap + 4));
    int bir = (int)(tbl & 7u);
    u32 off = tbl & ~0xffu;
    uintptr_t bar_phys = pci_bar_phys64(dev, bir);
    if (bar_phys == 0) {
        return -1;
    }
    uintptr_t virt =
        vmm_map_mmio((phys_addr_t)(bar_phys + off), (size_t)n * 16u);
    if (virt == 0) {
        return -1;
    }
    dev->msix_table = virt;
    dev->msix_nvec = n;
    u32 dest = apic_id();
    volatile struct msix_entry *table =
        (volatile struct msix_entry *)(uintptr_t)virt;
    u32 done = 0;
    for (u32 i = 0; i < n; i++) {
        int vector = irq_alloc_vector();
        if (vector < 0) {
            break;
        }
        struct msix_entry e;
        msix_entry_pack(&e, (u32)vector, dest, true); /* masked */
        table[i] = e;
        vectors_out[done] = (u32)vector;
        dev->msix_vectors[done] = (u32)vector;
        done++;
    }
    if (done == 0) {
        dev->msix_table = 0;
        dev->msix_nvec = 0;
        return -1;
    }
    dev->msix_nvec = done;
    /* Enable MSI-X with the function mask set; pci_msix_unmask()
     * clears it together with the per-vector mask. */
    ctrl = pci_config_read16(dev->bus, dev->slot, dev->func, (u8)(cap + 2));
    ctrl |= (u16)((1u << 15) | (1u << 14));
    pci_config_write16(dev->bus, dev->slot, dev->func, (u8)(cap + 2), ctrl);
    pci_disable_interrupts(dev);
    pci_enable_memory(dev);
    *nvec_out = done;
    return 0;
}

void pci_msix_mask(struct pci_device *dev, u32 index) {
    if (dev->msix_table == 0 || index >= dev->msix_nvec) {
        return;
    }
    volatile struct msix_entry *table =
        (volatile struct msix_entry *)(uintptr_t)dev->msix_table;
    table[index].ctrl |= 1u;
}

void pci_msix_unmask(struct pci_device *dev, u32 index) {
    if (dev->msix_table == 0 || index >= dev->msix_nvec) {
        return;
    }
    volatile struct msix_entry *table =
        (volatile struct msix_entry *)(uintptr_t)dev->msix_table;
    table[index].ctrl &= ~1u;
    /* Clear the function mask (keep MSI-X enabled). */
    u16 cap = dev->msix_cap_offset;
    u16 ctrl = pci_config_read16(dev->bus, dev->slot, dev->func, (u8)(cap + 2));
    ctrl |= (u16)(1u << 15);
    ctrl &= (u16)~(1u << 14);
    pci_config_write16(dev->bus, dev->slot, dev->func, (u8)(cap + 2), ctrl);
}

u32 pci_msi_enable(struct pci_device *dev) {
    if (!dev->msi_cap || dev->msi_vector != 0) {
        return dev->msi_vector;
    }
    u16 cap = dev->msi_cap_offset;
    u16 ctrl = pci_config_read16(dev->bus, dev->slot, dev->func, (u8)(cap + 2));
    bool is64 = (ctrl & (1u << 7)) != 0;
    int vector = irq_alloc_vector();
    if (vector < 0) {
        return 0;
    }
    u32 dest = apic_id();
    pci_config_write32(dev->bus, dev->slot, dev->func, (u8)(cap + 4),
                       0xfee00000u | ((dest & 0xffu) << 12));
    if (is64) {
        pci_config_write32(dev->bus, dev->slot, dev->func, (u8)(cap + 8), 0);
    }
    pci_config_write16(dev->bus, dev->slot, dev->func,
                       (u8)(cap + (is64 ? 12 : 10)), (u16)vector);
    /* MME=0 (one message), enable. */
    ctrl = pci_config_read16(dev->bus, dev->slot, dev->func, (u8)(cap + 2));
    ctrl &= (u16)~(7u << 4);
    ctrl |= 1u;
    pci_config_write16(dev->bus, dev->slot, dev->func, (u8)(cap + 2), ctrl);
    pci_disable_interrupts(dev);
    dev->msi_vector = (u32)vector;
    return (u32)vector;
}

static struct pci_device *alloc_device(void) {
    if (device_count >= PCI_MAX_DEVICES) {
        return 0;
    }
    struct pci_device *dev = &devices[device_count++];
    memset(dev, 0, sizeof(*dev));
    dev->next = device_list_head;
    device_list_head = dev;
    return dev;
}

static void probe_device(u8 bus, u8 slot, u8 func) {
    u32 vendor_device = pci_config_read32(bus, slot, func, 0x00);
    u16 vendor = (u16)(vendor_device & 0xffff);
    if (vendor == 0xffff) {
        return;
    }
    u16 device = (u16)(vendor_device >> 16);

    struct pci_device *dev = alloc_device();
    if (dev == 0) {
        return;
    }
    dev->bus = bus;
    dev->slot = slot;
    dev->func = func;
    dev->vendor = vendor;
    dev->device = device;
    dev->subvendor = pci_config_read16(bus, slot, func, 0x2c);
    dev->subdevice = pci_config_read16(bus, slot, func, 0x2e);
    u32 class_rev = pci_config_read32(bus, slot, func, 0x08);
    dev->revision = (u8)(class_rev & 0xff);
    dev->prog_if = (u8)((class_rev >> 8) & 0xff);
    dev->subclass = (u8)((class_rev >> 16) & 0xff);
    dev->class_code = (u8)((class_rev >> 24) & 0xff);
    dev->header_type = pci_config_read8(bus, slot, func, 0x0e);
    dev->irq_line = pci_config_read8(bus, slot, func, 0x3c);
    dev->irq_pin = pci_config_read8(bus, slot, func, 0x3d);
    pci_read_bars(dev);

    /* Locate MSI / MSI-X capabilities. */
    if (pci_config_read16(bus, slot, func, 0x06) & (1u << 4)) {
        u8 cap = pci_config_read8(bus, slot, func, 0x34);
        for (int i = 0; i < 64 && cap; i++) {
            u8 id = pci_config_read8(bus, slot, func, cap);
            if (id == 0x05) {
                dev->msi_cap = true;
                dev->msi_cap_offset = cap;
            } else if (id == 0x11) {
                dev->msix_cap = true;
                dev->msix_cap_offset = cap;
            }
            cap = pci_config_read8(bus, slot, func, cap + 1);
        }
    }
}

static void enumerate_bus(u8 bus, int depth);

static void enumerate_func(u8 bus, u8 slot, u8 func, int depth) {
    probe_device(bus, slot, func);
    struct pci_device *dev = 0;
    for (struct pci_device *d = device_list_head; d; d = d->next) {
        if (d->bus == bus && d->slot == slot && d->func == func) {
            dev = d;
            break;
        }
    }
    if (dev != 0 && (dev->class_code == 0x06 && dev->subclass == 0x04)) {
        /* PCI-to-PCI bridge: scan the secondary bus. */
        u8 secondary = pci_config_read8(bus, slot, func, 0x19);
        if (depth < 8 && secondary != 0) {
            enumerate_bus(secondary, depth + 1);
        }
    }
}

static void enumerate_bus(u8 bus, int depth) {
    for (u8 slot = 0; slot < 32; slot++) {
        u32 vendor_device = pci_config_read32(bus, slot, 0, 0x00);
        if ((vendor_device & 0xffff) == 0xffff) {
            continue;
        }
        bool multi = (pci_config_read8(bus, slot, 0, 0x0e) & 0x80) != 0;
        for (u8 func = 0; func < (multi ? 8 : 1); func++) {
            enumerate_func(bus, slot, func, depth);
        }
    }
}

void pci_enumerate(void) {
    device_count = 0;
    device_list_head = 0;
    enumerate_bus(0, 0);
    printf("pci: %u devices found\n", device_count);
    for (struct pci_device *d = device_list_head; d; d = d->next) {
        printf("pci: %02x:%02x.%x %04x:%04x class %02x.%02x.%02x irq %u%s%s\n",
               d->bus, d->slot, d->func, d->vendor, d->device, d->class_code,
               d->subclass, d->prog_if, d->irq_line,
               d->msi_cap ? " MSI" : "", d->msix_cap ? " MSI-X" : "");
    }
}

void pci_init(void) {
    pci_enumerate();
}

void pci_register_driver(struct pci_driver *drv) {
    drv->next = driver_list;
    driver_list = drv;
}

struct pci_device *pci_device_list(void) {
    return device_list_head;
}

struct pci_device *pci_find(u16 vendor, u16 device) {
    for (struct pci_device *d = device_list_head; d; d = d->next) {
        if (d->vendor == vendor && d->device == device) {
            return d;
        }
    }
    return 0;
}

/* Called by driver_init_all() to match drivers to devices. */
void pci_probe_drivers(void) {
    for (struct pci_device *d = device_list_head; d; d = d->next) {
        for (struct pci_driver *drv = driver_list; drv; drv = drv->next) {
            bool match = true;
            if (drv->vendor != 0 && drv->vendor != d->vendor) {
                match = false;
            }
            if (drv->device != 0 && drv->device != d->device) {
                match = false;
            }
            if (drv->subvendor != 0 && drv->subvendor != d->subvendor) {
                match = false;
            }
            if (drv->subdevice != 0 && drv->subdevice != d->subdevice) {
                match = false;
            }
            if (drv->class_mask != 0) {
                u32 class_id = ((u32)d->class_code << 16) | ((u32)d->subclass << 8)
                             | (u32)d->prog_if;
                if ((class_id & drv->class_mask) != drv->class_value) {
                    match = false;
                }
            }
            if (!match) {
                continue;
            }
            if (drv->probe != 0) {
                int ret = drv->probe(d);
                if (ret == 0) {
                    d->driver = drv;
                    break;
                }
            }
        }
    }
}
