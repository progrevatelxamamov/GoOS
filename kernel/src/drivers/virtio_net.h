/* virtio-net (legacy virtio-pci): lwIP netif over RX/TX vrings. */
#ifndef GOOS_DRIVERS_VIRTIO_NET_H
#define GOOS_DRIVERS_VIRTIO_NET_H

#include <base.h>
#include <lwip/err.h>

#ifdef __cplusplus
extern "C" {
#endif

struct vnet_dev;
struct netif;

void virtio_net_driver_init(void);

struct vnet_dev *vnet_probe_first(void);
struct netif *vnet_netif_of(struct vnet_dev *d);
err_t vnet_netif_init(struct netif *netif);
void vnet_start_rx(struct vnet_dev *d);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_VIRTIO_NET_H */
