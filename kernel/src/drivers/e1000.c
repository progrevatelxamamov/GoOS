/*
 * Intel 82540EM (e1000) Ethernet driver.
 *
 * PCI class 02:00:00, BAR0 MMIO, legacy 16-byte descriptor rings
 * (32 RX + 32 TX, 2048-byte DMA buffers each).  RX is drained by a
 * kernel thread: polled during bring-up, then MSI-X/MSI/INTx-driven
 * (ISR reads ICR and posts a semaphore; a timed re-poll covers lost
 * interrupts).  TX still completes by spinning on the descriptor
 * DD bit under a small atomic lock.
 *
 * Hardware is initialized at PCI probe time (before the scheduler);
 * the lwIP netif is attached later by net/goos_net.c.  Until the RX
 * thread starts, received frames simply accumulate in the ring.
 * Software checksums everywhere (lwIP computes them).
 */

#include <drivers/e1000.h>
#include <pci.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <arch/x86/interrupt.h>
#include <arch/x86/ioapic.h>
#include <sched.h>

#include <lwip/netif.h>
#include <lwip/etharp.h>
#include <lwip/pbuf.h>
#include <lwip/tcpip.h>
#include <netif/ethernet.h>

/* Registers (BAR0 offsets). */
#define E1000_CTRL   0x0000u
#define E1000_STATUS 0x0008u
#define E1000_ICR    0x00c0u
#define E1000_IMS    0x00d0u
#define E1000_IMC    0x00d8u
#define E1000_RCTL   0x0100u
#define E1000_TCTL   0x0400u
#define E1000_TIPG   0x0410u
#define E1000_RDBAL  0x2800u
#define E1000_RDBAH  0x2804u
#define E1000_RDLEN  0x2808u
#define E1000_RDH    0x2810u
#define E1000_RDT    0x2818u
#define E1000_TDBAL  0x3800u
#define E1000_TDBAH  0x3804u
#define E1000_TDLEN  0x3808u
#define E1000_TDH    0x3810u
#define E1000_TDT    0x3818u
#define E1000_MTA    0x5200u
#define E1000_RAL0   0x5400u
#define E1000_RAH0   0x5404u

#define E1000_IMS_LSC   (1u << 2)   /* link status change */
#define E1000_IMS_RXT0  (1u << 7)   /* receiver timer interrupt */

#define E1000_CTRL_SLU  (1u << 6)   /* set link up */
#define E1000_CTRL_ASDE (1u << 5)   /* auto-speed detection enable */
#define E1000_CTRL_RST  (1u << 26)  /* device reset */

#define E1000_STATUS_LU   (1u << 1) /* link up */
#define E1000_STATUS_FD   (1u << 0) /* full duplex */
#define E1000_STATUS_SPEED_MASK (3u << 6) /* 00=10Mb 01=100Mb 10=1Gb */

#define E1000_RCTL_EN    (1u << 1)
#define E1000_RCTL_BAM   (1u << 15) /* accept broadcast */
#define E1000_RCTL_SECRC (1u << 26) /* strip CRC */

#define E1000_TCTL_EN  (1u << 1)
#define E1000_TCTL_PSP (1u << 3) /* pad short packets */

#define E1000_RXD_STAT_DD 0x01u
#define E1000_TXD_STAT_DD 0x01u
#define E1000_TXD_CMD_EOP  (1u << 0)
#define E1000_TXD_CMD_IFCS (1u << 1)
#define E1000_TXD_CMD_RS   (1u << 3)

#define E1000_RX_COUNT 32u
#define E1000_TX_COUNT 32u
#define E1000_BUF_SIZE 2048u
#define E1000_SPIN_LIMIT 20000000u
#define E1000_MAX_NICS 2

struct e1000_rx_desc {
    u64 addr;
    u16 length;
    u16 checksum;
    u8 status;
    u8 errors;
    u16 special;
} GOPACKED;

struct e1000_tx_desc {
    u64 addr;
    u16 length;
    u8 cso;
    u8 cmd;
    u8 status;
    u8 css;
    u16 special;
} GOPACKED;

struct e1000_dev {
    struct pci_device *pci;
    volatile u8 *mmio;
    u8 mac[6];
    struct netif netif;
    bool netif_ready;

    volatile struct e1000_rx_desc *rx;
    uintptr_t rx_phys;
    void *rx_bufs;      /* E1000_RX_COUNT * E1000_BUF_SIZE */
    uintptr_t rx_bufs_phys;
    u32 rx_poll;        /* next descriptor to reap */

    volatile struct e1000_tx_desc *tx;
    uintptr_t tx_phys;
    void *tx_bufs;
    uintptr_t tx_bufs_phys;
    u32 tx_tail;
    volatile u32 tx_lock;

    bool link_up;
    bool used;
    unsigned index;

    struct semaphore rx_sem; /* posted by the ISR on RXT0/LSC */
    bool irqs_on;
};

static struct e1000_dev e1000_devs[E1000_MAX_NICS];
static u32 e1000_count;

static u32 e1000_rd(struct e1000_dev *d, u32 off) {
    return *(volatile u32 *)(d->mmio + off);
}

static void e1000_wr(struct e1000_dev *d, u32 off, u32 val) {
    *(volatile u32 *)(d->mmio + off) = val;
}

static void *e1000_alloc_pages(u32 pages, uintptr_t *phys_out) {
    uintptr_t phys = pmm_alloc_contig(pages, 1);
    if (phys == 0) {
        return 0;
    }
    void *virt = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    memset(virt, 0, (size_t)pages * PAGE_SIZE_4K);
    *phys_out = phys;
    return virt;
}

static void e1000_tx_lock(struct e1000_dev *d) {
    while (__atomic_exchange_n(&d->tx_lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        go_cpu_relax();
    }
}

static void e1000_tx_unlock(struct e1000_dev *d) {
    __atomic_store_n(&d->tx_lock, 0u, __ATOMIC_RELEASE);
}

/* ------------------------------------------------------------------ */
/* lwIP callbacks                                                      */
/* ------------------------------------------------------------------ */

static err_t e1000_low_level_output(struct netif *netif, struct pbuf *p) {
    struct e1000_dev *d = (struct e1000_dev *)netif->state;
    u32 tot = p->tot_len;
    if (tot > E1000_BUF_SIZE) {
        return ERR_BUF;
    }
    e1000_tx_lock(d);
    u32 idx = d->tx_tail;
    u8 *dst = (u8 *)d->tx_bufs + (size_t)idx * E1000_BUF_SIZE;
    for (struct pbuf *q = p; q != 0; q = q->next) {
        memcpy(dst, q->payload, q->len);
        dst += q->len;
    }
    volatile struct e1000_tx_desc *desc = &d->tx[idx];
    desc->addr = (u64)(d->tx_bufs_phys + (uintptr_t)idx * E1000_BUF_SIZE);
    desc->length = (u16)tot;
    desc->cso = 0;
    desc->css = 0;
    desc->special = 0;
    desc->status = 0;
    desc->cmd = E1000_TXD_CMD_EOP | E1000_TXD_CMD_IFCS | E1000_TXD_CMD_RS;
    fence();
    u32 next = (idx + 1) % E1000_TX_COUNT;
    e1000_wr(d, E1000_TDT, next);
    d->tx_tail = next;

    bool done = false;
    for (u32 spun = 0; spun < E1000_SPIN_LIMIT; spun++) {
        if ((desc->status & E1000_TXD_STAT_DD) != 0) {
            done = true;
            break;
        }
        go_cpu_relax();
    }
    e1000_tx_unlock(d);
    return done ? ERR_OK : ERR_TIMEOUT;
}

err_t e1000_netif_init(struct netif *netif) {
    struct e1000_dev *d = (struct e1000_dev *)netif->state;
    netif->hwaddr_len = 6;
    memcpy(netif->hwaddr, d->mac, 6);
    netif->mtu = 1500;
    netif->name[0] = 'e';
    netif->name[1] = (char)('0' + (d->index % 10));
    netif->output = etharp_output;
    netif->linkoutput = e1000_low_level_output;
    netif->flags = NETIF_FLAG_BROADCAST | NETIF_FLAG_ETHARP;
    d->netif_ready = true;
    return ERR_OK;
}

/* ------------------------------------------------------------------ */
/* RX poll thread                                                      */
/* ------------------------------------------------------------------ */

static void e1000_rx_thread(void *arg) {
    struct e1000_dev *d = (struct e1000_dev *)arg;
    for (;;) {
        bool any = false;
        u32 idx = d->rx_poll;
        volatile struct e1000_rx_desc *desc = &d->rx[idx];
        while ((desc->status & E1000_RXD_STAT_DD) != 0) {
            any = true;
            fence();
            u16 len = desc->length;
            if (len >= 14 && d->netif_ready) {
                struct pbuf *p = pbuf_alloc(PBUF_RAW, len, PBUF_RAM);
                if (p != 0) {
                    const void *buf = (const u8 *)d->rx_bufs +
                                      (size_t)idx * E1000_BUF_SIZE;
                    pbuf_take(p, buf, len);
                    LOCK_TCPIP_CORE();
                    err_t err = d->netif.input(p, &d->netif);
                    UNLOCK_TCPIP_CORE();
                    if (err != ERR_OK) {
                        pbuf_free(p);
                    }
                }
            }
            desc->status = 0;
            fence();
            /* Hand this descriptor back to the hardware. */
            e1000_wr(d, E1000_RDT, idx);
            idx = (idx + 1) % E1000_RX_COUNT;
            desc = &d->rx[idx];
        }
        d->rx_poll = idx;

        if (d->netif_ready) {
            bool up = (e1000_rd(d, E1000_STATUS) & E1000_STATUS_LU) != 0;
            if (up != d->link_up) {
                d->link_up = up;
                char macstr[24];
                snprintf(macstr, sizeof(macstr), "%02x:%02x:%02x:%02x:%02x:%02x",
                         d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4],
                         d->mac[5]);
                printf("e1000: link %s (%s)\n", up ? "up" : "down", macstr);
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
            if (d->irqs_on) {
                (void)sem_down_timeout(&d->rx_sem, 2);
            } else {
                thread_sleep(1);
            }
        }
    }
}

static void e1000_irq_handler(u32 irq, struct interrupt_frame *frame,
                              void *arg) {
    (void)irq;
    (void)frame;
    struct e1000_dev *d = (struct e1000_dev *)arg;
    u32 icr = e1000_rd(d, E1000_ICR); /* reading ICR clears the bits */
    if ((icr & (E1000_IMS_RXT0 | E1000_IMS_LSC)) != 0 && sched_ready()) {
        sem_up(&d->rx_sem);
    }
}

void e1000_start_rx(struct e1000_dev *d) {
    /* Arm interrupts now that the scheduler is up (the RX thread is
     * created right after): MSI-X, then MSI, then legacy INTx. */
    u32 vectors[1];
    u32 nvec = 0;
    u32 vector = 0;
    if (pci_msix_enable(d->pci, 1, vectors, &nvec) == 0 && nvec > 0) {
        vector = vectors[0];
    } else {
        vector = pci_msi_enable(d->pci);
    }
    bool intx = false;
    if (vector == 0 && d->pci->irq_pin != 0 && d->pci->irq_line != 0 &&
        (u32)d->pci->irq_line < IRQ_COUNT) {
        u32 irq = d->pci->irq_line;
        ioapic_set_gsi(irq, IRQ_BASE + irq, 0, true, true);
        vector = IRQ_BASE + irq;
        intx = true;
    }
    if (vector != 0 &&
        irq_install(vector - IRQ_BASE, e1000_irq_handler, d) == 0) {
        if (intx) {
            u16 cmd = pci_config_read16(d->pci->bus, d->pci->slot,
                                        d->pci->func, 0x04);
            cmd &= (u16)~(1u << 10); /* INTx enable */
            pci_config_write16(d->pci->bus, d->pci->slot, d->pci->func,
                               0x04, cmd);
        }
        e1000_wr(d, E1000_IMS, E1000_IMS_RXT0 | E1000_IMS_LSC);
        if (d->pci->msix_table != 0) {
            pci_msix_unmask(d->pci, 0);
        }
        d->irqs_on = true;
        printf("e1000: interrupts enabled (vector 0x%x)\n", vector);
    }
    thread_create("e1000rx", e1000_rx_thread, d, KSTACK_SIZE, true);
}

/* ------------------------------------------------------------------ */
/* Probe                                                               */
/* ------------------------------------------------------------------ */

static int e1000_hw_init(struct e1000_dev *d) {
    sem_init(&d->rx_sem, 0);
    /* Mask interrupts for now (armed in e1000_start_rx), reset. */
    e1000_wr(d, E1000_IMC, 0xffffffffu);
    e1000_wr(d, E1000_IMS, 0);
    u32 ctrl = e1000_rd(d, E1000_CTRL);
    e1000_wr(d, E1000_CTRL, ctrl | E1000_CTRL_RST);
    for (u32 spun = 0; spun < E1000_SPIN_LIMIT; spun++) {
        if ((e1000_rd(d, E1000_CTRL) & E1000_CTRL_RST) == 0) {
            break;
        }
        go_cpu_relax();
    }

    /* MAC from the receive address registers (QEMU preloads them). */
    u32 ral = e1000_rd(d, E1000_RAL0);
    u32 rah = e1000_rd(d, E1000_RAH0);
    d->mac[0] = (u8)(ral & 0xffu);
    d->mac[1] = (u8)((ral >> 8) & 0xffu);
    d->mac[2] = (u8)((ral >> 16) & 0xffu);
    d->mac[3] = (u8)((ral >> 24) & 0xffu);
    d->mac[4] = (u8)(rah & 0xffu);
    d->mac[5] = (u8)((rah >> 8) & 0xffu);
    e1000_wr(d, E1000_RAH0, rah | (1u << 31)); /* AV: accept valid */

    /* Clear the multicast table. */
    for (u32 i = 0; i < 128; i++) {
        e1000_wr(d, E1000_MTA + i * 4, 0);
    }

    /* RX ring. */
    d->rx = (volatile struct e1000_rx_desc *)e1000_alloc_pages(1, &d->rx_phys);
    d->rx_bufs = e1000_alloc_pages((E1000_RX_COUNT * E1000_BUF_SIZE) / PAGE_SIZE_4K,
                                   &d->rx_bufs_phys);
    if (d->rx == 0 || d->rx_bufs == 0) {
        printf("e1000: RX allocation failed\n");
        return -1;
    }
    for (u32 i = 0; i < E1000_RX_COUNT; i++) {
        d->rx[i].addr = (u64)(d->rx_bufs_phys + (uintptr_t)i * E1000_BUF_SIZE);
        d->rx[i].status = 0;
        d->rx[i].length = 0;
    }
    d->rx_poll = 0;
    fence();
    e1000_wr(d, E1000_RDBAL, (u32)(d->rx_phys & 0xffffffffu));
    e1000_wr(d, E1000_RDBAH, (u32)((u64)d->rx_phys >> 32));
    e1000_wr(d, E1000_RDLEN, E1000_RX_COUNT * sizeof(struct e1000_rx_desc));
    e1000_wr(d, E1000_RDH, 0);
    e1000_wr(d, E1000_RDT, E1000_RX_COUNT - 1);
    e1000_wr(d, E1000_RCTL, E1000_RCTL_EN | E1000_RCTL_BAM | E1000_RCTL_SECRC);

    /* TX ring. */
    d->tx = (volatile struct e1000_tx_desc *)e1000_alloc_pages(1, &d->tx_phys);
    d->tx_bufs = e1000_alloc_pages((E1000_TX_COUNT * E1000_BUF_SIZE) / PAGE_SIZE_4K,
                                   &d->tx_bufs_phys);
    if (d->tx == 0 || d->tx_bufs == 0) {
        printf("e1000: TX allocation failed\n");
        return -1;
    }
    for (u32 i = 0; i < E1000_TX_COUNT; i++) {
        d->tx[i].status = E1000_TXD_STAT_DD; /* free at reset */
        d->tx[i].cmd = 0;
    }
    d->tx_tail = 0;
    fence();
    e1000_wr(d, E1000_TDBAL, (u32)(d->tx_phys & 0xffffffffu));
    e1000_wr(d, E1000_TDBAH, (u32)((u64)d->tx_phys >> 32));
    e1000_wr(d, E1000_TDLEN, E1000_TX_COUNT * sizeof(struct e1000_tx_desc));
    e1000_wr(d, E1000_TDH, 0);
    e1000_wr(d, E1000_TDT, 0);
    e1000_wr(d, E1000_TIPG, 10u | (8u << 10) | (10u << 20));
    e1000_wr(d, E1000_TCTL, E1000_TCTL_EN | E1000_TCTL_PSP);

    ctrl = e1000_rd(d, E1000_CTRL);
    e1000_wr(d, E1000_CTRL, (ctrl | E1000_CTRL_SLU | E1000_CTRL_ASDE) &
                            ~E1000_CTRL_RST);

    u32 status = e1000_rd(d, E1000_STATUS);
    const char *speed = "10Mb";
    u32 spd = (status >> 6) & 3u;
    if (spd == 1) {
        speed = "100Mb";
    } else if (spd == 2) {
        speed = "1Gb";
    }
    printf("e1000: mac %02x:%02x:%02x:%02x:%02x:%02x, link %s (%s)\n",
           d->mac[0], d->mac[1], d->mac[2], d->mac[3], d->mac[4], d->mac[5],
           (status & E1000_STATUS_LU) ? "up" : "down", speed);
    return 0;
}

static int e1000_probe(struct pci_device *dev) {
    if (e1000_count >= E1000_MAX_NICS) {
        return -1;
    }
    struct e1000_dev *d = &e1000_devs[e1000_count];
    memset(d, 0, sizeof(*d));
    d->pci = dev;
    d->index = e1000_count;

    u32 bar_lo = pci_config_read32(dev->bus, dev->slot, dev->func, 0x10);
    if ((bar_lo & 1u) != 0) {
        return -1; /* IO BAR, e1000 is MMIO */
    }
    u64 bar_phys = (u64)(bar_lo & ~0xfu);
    if (((bar_lo >> 1) & 3u) == 2u) {
        u32 bar_hi = pci_config_read32(dev->bus, dev->slot, dev->func, 0x14);
        bar_phys |= (u64)(bar_hi & ~0xfu) << 32;
    }
    if (bar_phys == 0) {
        return -1;
    }

    pci_enable_memory(dev);
    pci_enable_bus_master(dev);
    pci_disable_interrupts(dev); /* INTx off; MSI from e1000_start_rx */

    uintptr_t mmio = vmm_map_mmio((phys_addr_t)bar_phys, 0x20000);
    if (mmio == 0) {
        return -1;
    }
    d->mmio = (volatile u8 *)mmio;

    if (e1000_hw_init(d) != 0) {
        memset(d, 0, sizeof(*d));
        return -1;
    }
    d->used = true;
    e1000_count++;
    d->link_up = (e1000_rd(d, E1000_STATUS) & E1000_STATUS_LU) != 0;
    return 0;
}

struct e1000_dev *e1000_probe_first(void) {
    for (u32 i = 0; i < E1000_MAX_NICS; i++) {
        if (e1000_devs[i].used) {
            return &e1000_devs[i];
        }
    }
    return 0;
}

struct netif *e1000_netif_of(struct e1000_dev *d) {
    return d != 0 ? &d->netif : 0;
}

static struct pci_driver e1000_driver = {
    .name = "e1000",
    .vendor = 0x8086,
    .class_mask = 0xffffffu,
    .class_value = (0x02u << 16),
    .probe = e1000_probe,
};

void e1000_driver_init(void) {
    pci_register_driver(&e1000_driver);
}
