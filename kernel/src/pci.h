/* PCI / PCI Express. */
#ifndef GOOS_PCI_H
#define GOOS_PCI_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PCI_MAX_DEVICES 1024

struct pci_driver;

struct pci_device {
    u8 bus, slot, func;
    u16 vendor, device;
    u16 subvendor, subdevice;
    u8 class_code, subclass, prog_if, revision;
    u8 header_type;
    u32 bar[6];
    u8 bar_size[6];
    bool bar_io[6];
    u8 irq_line;
    u8 irq_pin;
    bool msi_cap;
    bool msix_cap;
    u16 msi_cap_offset;
    u16 msix_cap_offset;
    void *drv_data;
    const struct pci_driver *driver;
    struct pci_device *next;
};

struct pci_driver {
    const char *name;
    u16 vendor;
    u16 device;
    u16 subvendor;
    u16 subdevice;
    u32 class_mask;
    u32 class_value;
    int (*probe)(struct pci_device *dev);
    struct pci_driver *next;
};

void pci_init(void);
void pci_enumerate(void);
void pci_register_driver(struct pci_driver *drv);
struct pci_device *pci_device_list(void);
struct pci_device *pci_find(u16 vendor, u16 device);

u32  pci_config_read32(u8 bus, u8 slot, u8 func, u8 offset);
u16 pci_config_read16(u8 bus, u8 slot, u8 func, u8 offset);
u8  pci_config_read8(u8 bus, u8 slot, u8 func, u8 offset);
void pci_config_write32(u8 bus, u8 slot, u8 func, u8 offset, u32 value);
void pci_config_write16(u8 bus, u8 slot, u8 func, u8 offset, u16 value);
void pci_config_write8(u8 bus, u8 slot, u8 func, u8 offset, u8 value);

void pci_enable_bus_master(struct pci_device *dev);
void pci_enable_memory(struct pci_device *dev);
void pci_enable_io(struct pci_device *dev);
void pci_disable_interrupts(struct pci_device *dev);
void pci_read_bars(struct pci_device *dev);
uintptr_t pci_bar_phys(struct pci_device *dev, int index);

/* ECAM (MCFG) support. */
void pci_set_ecam(phys_addr_t base, u8 start_bus, u8 end_bus);
bool pci_ecam_active(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_PCI_H */
