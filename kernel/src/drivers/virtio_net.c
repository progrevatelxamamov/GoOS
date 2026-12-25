/*
 * virtio-net over legacy virtio-pci: queue 0 = RX, queue 1 = TX,
 * no checksum/GSO features negotiated, so every buffer starts with
 * a zeroed 10-byte virtio_net_hdr.  RX is drained by a polled
 * thread (also tracks the config link status); TX is synchronous
 * under an atomic lock.  Buffers are 1:1 with descriptor indices.
 */

#include <drivers/virtio_net.h>
#include <drivers/virtio.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <sched.h>

#include <lwip/netif.h>
#include <lwip/etharp.h>
#include <lwip/pbuf.h>
#include <lwip/tcpip.h>
#include <netif/ethernet.h>

#define VNET_HDR_LEN 10u
#define VNET_QUEUE_WANT 128u
#define VNET_BUF_COUNT 32u
#define VNET_BUF_SIZE 2048u
#define VNET_MAX_DEVS 2
#define VNET_SPIN_LIMIT 50000000u

#define VNET_CFG_MAC_OFF 0u
#define VNET_CFG_STATUS_OFF 6u
#define VNET_S_LINK_UP 1u

struct vnet_dev {
    struct virtio_dev vd;
    u8 mac[6];
    struct netif netif;
    bool netif_ready;
    void *rx_bufs;
    uintptr_t rx_bufs_phys;
    void *tx_bufs;
    uintptr_t tx_bufs_phys;
    volatile u32 tx_lock;
    bool link_up;
    bool used;
    unsigned index;
};

static struct vnet_dev vnet_devs[VNET_MAX_DEVS];
static u32 vnet_count;

static void *vnet_alloc_pages(u32 pages, uintptr_t *phys_out) {
    uintptr_t phys = pmm_alloc_contig(pages, 1);
    if (phys == 0) {
        return 0;
    }
    void *virt = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    memset(virt, 0, (size_t)pages * PAGE_SIZE_4K);
    *phys_out = phys;
    return virt;
}

static void vnet_tx_lock(struct vnet_dev *d) {
    while (__atomic_exchange_n(&d->tx_lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        go_cpu_relax();
    }
}

static void vnet_tx_unlock(struct vnet_dev *d) {
    __atomic_store_n(&d->tx_lock, 0u, __ATOMIC_RELEASE);
}

/* Post one RX buffer (descriptor idx doubles as the buffer slot). */
static void vnet_rx_post(struct vnet_dev *d, u16 idx) {
    struct vring *vq = &d->vd.vrings[0];
    struct virtio_ring_desc *desc = &vq->desc[idx];
    desc->addr = (u64)(d->rx_bufs_phys + (uintptr_t)idx * VNET_BUF_SIZE);
    desc->len = VNET_BUF_SIZE;
    desc->flags = VRING_DESC_F_WRITE;
    desc->next = 0;
    fence();
    vring_push(&d->vd, 0, vq, idx);
}

static err_t vnet_low_level_output(struct netif *netif, struct pbuf *p) {
    struct vnet_dev *d = (struct vnet_dev *)netif->state;
    u32 tot = p->tot_len;
    if (tot + VNET_HDR_LEN > VNET_BUF_SIZE) {
        return ERR_BUF;
    }
    struct vring *vq = &d->vd.vrings[1];
    vnet_tx_lock(d);
    u16 idx = vring_alloc_desc(vq);
    if (idx == 0xffffu) {
        vnet_tx_unlock(d);
        return ERR_MEM;
    }
    u8 *dst = (u8 *)d->tx_bufs + (size_t)idx * VNET_BUF_SIZE;
    memset(dst, 0, VNET_HDR_LEN);
    dst += VNET_HDR_LEN;
    for (struct pbuf *q = p; q != 0; q = q->next) {
        memcpy(dst, q->payload, q->len);
        dst += q->len;
    }
    struct virtio_ring_desc *desc = &vq->desc[idx];
    desc->addr = (u64)(d->tx_bufs_phys + (uintptr_t)idx * VNET_BUF_SIZE);
    desc->len = VNET_HDR_LEN + tot;
    desc->flags = 0;
    desc->next = 0;
    fence();
    vring_push(&d->vd, 1, vq, idx);

    bool done = false;
    if (d->vd.irqs_on && sched_ready()) {
        for (u32 iter = 0; iter < 1000 && !done; iter++) {
            u32 id = 0;
            if (vring_poll_used(vq, &id, 0)) {
                if (id == idx) {
                    done = true;
                }
            } else {
                (void)virtio_wait_step(&d->vd, 1);
            }
        }
    } else {
        for (u32 spun = 0; spun < VNET_SPIN_LIMIT && !done; spun++) {
            u32 id = 0;
            if (vring_poll_used(vq, &id, 0)) {
                if (id == idx) {
                    done = true;
                }
            } else {
                go_cpu_relax();
            }
        }
    }
    vring_free_chain(vq, idx);
    vnet_tx_unlock(d);
    return done ? ERR_OK : ERR_TIMEOUT;
}

err_t vnet_netif_init(struct netif *netif) {
    struct vnet_dev *d = (struct vnet_dev *)netif->state;
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, d->mac, 6);
    netif->mtu = 1500;
    netif->name[0] = 'e';
    netif->name[1] = (char)('0' + (d->index % 10));
    netif->output = etharp_output;
    netif->linkoutput = vnet_low_level_output;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;
    d->netif_ready = true;
    return ERR_OK;
}

static void vnet_rx_thread(void *arg) {
    struct vnet_dev *d = (struct vnet_dev *)arg;
    struct vring *vq = &d->vd.vrings[0];
    for (;;) {
        bool any = false;
        u32 id = 0;
        u32 len = 0;
        while (vring_poll_used(vq, &id, &len)) {
            any = true;
            if (id < VNET_BUF_COUNT && len > VNET_HDR_LEN && d->netif_ready) {
                u32 flen = len - VNET_HDR_LEN;
                if (flen >= 14) {
                    struct pbuf *p = pbuf_alloc(PBUF_RAW, flen, PBUF_RAM);
                    if (p != 0) {
                        const void *buf = (const u8 *)d->rx_bufs +
                                          (size_t)id * VNET_BUF_SIZE +
                                          VNET_HDR_LEN;
                        pbuf_take(p, buf, flen);
                        LOCK_TCPIP_CORE();
                        err_t err = d->netif.input(p, &d->netif);
                        UNLOCK_TCPIP_CORE();
                        if (err != ERR_OK) {
                            pbuf_free(p);
                        }
                    }
                }
            }
            if (id < VNET_BUF_COUNT) {
                vnet_rx_post(d, (u16)id);
            }
        }

        if (d->netif_ready) {
            u16 st = virtio_config_read16(&d->vd, VNET_CFG_STATUS_OFF);
            bool up = (st & VNET_S_LINK_UP) != 0;
            if (up != d->link_up) {
                d->link_up = up;
                char macstr[24];
                snprintf(macstr, sizeof(macstr), "%02x:%02x:%02x:%02x:%02x:%02x",
                         d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4],
                         d->mac[5]);
                printf("virtio-net: link %s (%s)\n", up ? "up" : "down", macstr);
                LOCK_TCPIP_CORE();
                if (up) {
                    netif_set_link_up(&d->netif);
                } else {
                    netif_set_link_down(&d->netif);
                }
                UNLOCK_TCPIP_CORE();
            }
        }
        if (!any) {
            if (d->vd.irqs_on) {
                (void)virtio_wait_step(&d->vd, 0);
            } else {
                thread_sleep(1);
            }
        }
    }
}

void vnet_start_rx(struct vnet_dev *d) {
    thread_create("vnetrx", vnet_rx_thread, d, KSTACK_SIZE, true);
}

static int vnet_probe(struct pci_device *dev) {
    if (dev->device != 0x1000 && dev->device != 0x1041) {
        return -1; /* not a network device (legacy 0x1000 / modern 0x1041) */
    }
    if (vnet_count >= VNET_MAX_DEVS) {
        return -1;
    }
    struct vnet_dev *d = &vnet_devs[vnet_count];
    memset(d, 0, sizeof(*d));
    d->index = vnet_count;

    if (virtio_dev_init(&d->vd, dev, VIRTIO_F_VERSION_1) != 0) {
        return -1;
    }
    if (vring_init(&d->vd, 0, VNET_QUEUE_WANT) != 0 ||
        vring_init(&d->vd, 1, VNET_QUEUE_WANT) != 0) {
        return -1;
    }
    if (d->vd.vrings[0].num < VNET_BUF_COUNT || d->vd.vrings[1].num < 8) {
        printf("virtio-net: queues too small\n");
        return -1;
    }
    d->rx_bufs = vnet_alloc_pages((VNET_BUF_COUNT * VNET_BUF_SIZE) / PAGE_SIZE_4K,
                                  &d->rx_bufs_phys);
    d->tx_bufs = vnet_alloc_pages((VNET_BUF_COUNT * VNET_BUF_SIZE) / PAGE_SIZE_4K,
                                  &d->tx_bufs_phys);
    if (d->rx_bufs == 0 || d->tx_bufs == 0) {
        printf("virtio-net: buffer allocation failed\n");
        return -1;
    }
    for (u32 i = 0; i < 6; i++) {
        d->mac[i] = virtio_config_read8(&d->vd, VNET_CFG_MAC_OFF + i);
    }
    if (d->mac[0] == 0 && d->mac[1] == 0 && d->mac[2] == 0 && d->mac[3] == 0 &&
        d->mac[4] == 0 && d->mac[5] == 0) {
        d->mac[0] = 0x52;
        d->mac[1] = 0x54;
        d->mac[2] = 0x00;
        d->mac[5] = (u8)(0x10 + d->index);
    }

    /* Pre-post all RX buffers before DRIVER_OK. */
    struct vring *rxq = &d->vd.vrings[0];
    u16 posted[VNET_BUF_COUNT];
    u32 nposted = 0;
    for (u32 i = 0; i < VNET_BUF_COUNT; i++) {
        u16 idx = vring_alloc_desc(rxq);
        if (idx == 0xffffu) {
            break;
        }
        rxq->desc[idx].addr =
            (u64)(d->rx_bufs_phys + (uintptr_t)idx * VNET_BUF_SIZE);
        rxq->desc[idx].len = VNET_BUF_SIZE;
        rxq->desc[idx].flags = VRING_DESC_F_WRITE;
        rxq->desc[idx].next = 0;
        posted[nposted++] = idx;
    }
    fence();
    for (u32 i = 0; i < nposted; i++) {
        vring_push(&d->vd, 0, rxq, posted[i]);
    }

    virtio_dev_start(&d->vd);
    printf("virtio-net: mac %02x:%02x:%02x:%02x:%02x:%02x\n", d->mac[0],
           d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5]);

    d->used = true;
    vnet_count++;
    return 0;
}

struct vnet_dev *vnet_probe_first(void) {
    for (u32 i = 0; i < VNET_MAX_DEVS; i++) {
        if (vnet_devs[i].used) {
            return &vnet_devs[i];
        }
    }
    return 0;
}

struct netif *vnet_netif_of(struct vnet_dev *d) {
    return d != 0 ? &d->netif : 0;
}

static struct pci_driver vnet_driver = {
    .name = "virtio-net",
    .vendor = 0x1af4,
    .device = 0, /* wildcard: probe validates 0x1000/0x1041 */
    .probe = vnet_probe,
};

void virtio_net_driver_init(void) {
    pci_register_driver(&vnet_driver);
}
