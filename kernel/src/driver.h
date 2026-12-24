/* Driver registry. */
#ifndef GOOS_DRIVER_H
#define GOOS_DRIVER_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void driver_init_all(void);
void driver_list_all(void);

/* Called by the PCI bus scanner. */
void pci_probe_drivers(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVER_H */
