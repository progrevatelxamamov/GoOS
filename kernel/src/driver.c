#include <driver.h>
#include <pci.h>
#include <stdio.h>

#include <drivers/nvme.h>
#include <drivers/ahci.h>
#include <drivers/xhci.h>
#include <drivers/e1000.h>
#include <drivers/virtio_blk.h>
#include <drivers/virtio_net.h>
#include <drivers/virtio_input.h>
#include <drivers/ac97.h>

void driver_init_all(void) {
    /* Register all built-in PCI drivers, then probe the bus. */
    nvme_driver_init();
    ahci_driver_init();
    xhci_driver_init();
    e1000_driver_init();
    virtio_blk_driver_init();
    virtio_net_driver_init();
    virtio_input_driver_init();
    ac97_driver_init();

    printf("drivers: probing PCI devices\n");
    pci_probe_drivers();
    printf("drivers: probe complete\n");
}

void driver_list_all(void) {
    printf("drivers: attached devices\n");
    for (struct pci_device *d = pci_device_list(); d; d = d->next) {
        if (d->driver != 0) {
            printf("  %02x:%02x.%x %04x:%04x -> %s\n", d->bus, d->slot,
                   d->func, d->vendor, d->device, d->driver->name);
        }
    }
}
