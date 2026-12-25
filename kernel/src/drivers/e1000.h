/* Intel 82540EM (e1000) Ethernet driver: PCI MMIO, legacy descriptor
 * rings, polled RX from a kernel thread, lwIP netif glue. */
#ifndef GOOS_DRIVERS_E1000_H
#define GOOS_DRIVERS_E1000_H

#include <base.h>
#include <lwip/err.h>

#ifdef __cplusplus
extern "C" {
#endif

struct e1000_dev;
struct netif;

void e1000_driver_init(void);

/* First probed NIC (or NULL).  Hardware is initialized at probe time;
 * the lwIP netif is attached later by the network bring-up thread. */
struct e1000_dev *e1000_probe_first(void);
struct netif *e1000_netif_of(struct e1000_dev *d);

/* lwIP netif init callback (fills hwaddr/mtu/output from the NIC). */
err_t e1000_netif_init(struct netif *netif);

/* Start the polled-RX kernel thread (call after netif_add). */
void e1000_start_rx(struct e1000_dev *d);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_E1000_H */
