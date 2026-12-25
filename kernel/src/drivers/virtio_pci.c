/*
 * virtio-pci core: legacy I/O BAR transport and modern MMIO
 * transport (capability-based) behind one vring API.
 *
 * Legacy offsets and modern common-config offsets follow the virtio
 * spec (cross-checked with Linux uapi virtio_pci.h): the whole vring
 * lives in page-aligned DMA memory; legacy programs it by PFN
 * (phys >> 12), modern by explicit desc/avail/used addresses.
 *
 * Modern feature negotiation is 64-bit (two selects) and requires
 * VIRTIO_F_VERSION_1; callers pass it in want_features and the
 * legacy path simply masks it away.
 *
 * Ring layout inside the allocation (both transports):
 *   desc[num] (16B each) | avail {flags, idx, ring[num], used_event}
 *   | used {flags, idx, ring[num] {id,len}, avail_event}
 * with the used ring 4-byte aligned after the avail ring.
 */

#include <drivers/virtio.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <arch/x86/interrupt.h>
#include <arch/x86/ioapic.h>

#define VIRTIO_SPIN_LIMIT 20000000u
#define VPCI_MMIO_MAP_SIZE 0x10000u
#define VIRTIO_MSI_NO_VECTOR 0xffffu

/* Modern common-config offsets (struct virtio_pci_common_cfg). */
#define VPC_DEVICE_FEATURE_SELECT 0u
#define VPC_DEVICE_FEATURE        4u
#define VPC_GUEST_FEATURE_SELECT  8u
#define VPC_GUEST_FEATURE         12u
#define VPC_MSIX_CONFIG           16u
#define VPC_NUM_QUEUES            18u
#define VPC_STATUS                20u
#define VPC_QUEUE_SELECT          22u
#define VPC_QUEUE_SIZE            24u
#define VPC_QUEUE_MSIX_VECTOR     26u
#define VPC_QUEUE_ENABLE          28u
#define VPC_QUEUE_NOTIFY_OFF      30u
#define VPC_QUEUE_DESC_LO         32u
#define VPC_QUEUE_DESC_HI         36u
#define VPC_QUEUE_AVAIL_LO        40u
#define VPC_QUEUE_AVAIL_HI        44u
#define VPC_QUEUE_USED_LO         48u
#define VPC_QUEUE_USED_HI         52u

/* PCI capability types. */
#define VPCI_CAP_COMMON_CFG  1u
#define VPCI_CAP_NOTIFY_CFG  2u
#define VPCI_CAP_ISR_CFG     3u
#define VPCI_CAP_DEVICE_CFG  4u
#define PCI_CAP_ID_VNDR      0x09u

/* ------------------------------------------------------------------ */
/* Legacy I/O access                                                   */
/* ------------------------------------------------------------------ */

static u8 vp_rd8(struct virtio_dev *d, u32 off) {
    return inb((u16)(d->io_base + off));
}

static void vp_wr8(struct virtio_dev *d, u32 off, u8 val) {
    outb((u16)(d->io_base + off), val);
}

static u16 vp_rd16(struct virtio_dev *d, u32 off) {
    return inw((u16)(d->io_base + off));
}

static void vp_wr16(struct virtio_dev *d, u32 off, u16 val) {
    outw((u16)(d->io_base + off), val);
}

static u32 vp_rd32(struct virtio_dev *d, u32 off) {
    return inl((u16)(d->io_base + off));
}

static void vp_wr32(struct virtio_dev *d, u32 off, u32 val) {
    outl((u16)(d->io_base + off), val);
}

/* ------------------------------------------------------------------ */
/* Modern MMIO accessors                                               */
/* ------------------------------------------------------------------ */

static u8 mm_rd8(volatile u8 *base, u32 off) {
    return *(volatile u8 *)(base + off);
}

static void mm_wr8(volatile u8 *base, u32 off, u8 v) {
    *(volatile u8 *)(base + off) = v;
}

static u16 mm_rd16(volatile u8 *base, u32 off) {
    return *(volatile u16 *)(base + off);
}

static void mm_wr16(volatile u8 *base, u32 off, u16 v) {
    *(volatile u16 *)(base + off) = v;
}

static u32 mm_rd32(volatile u8 *base, u32 off) {
    return *(volatile u32 *)(base + off);
}

static void mm_wr32(volatile u8 *base, u32 off, u32 v) {
    *(volatile u32 *)(base + off) = v;
}

/* ------------------------------------------------------------------ */
/* Device config space                                                 */
/* ------------------------------------------------------------------ */

u8 virtio_config_read8(struct virtio_dev *d, u32 off) {
    if (d->modern) {
        return mm_rd8(d->device_cfg, off);
    }
    return vp_rd8(d, VPCI_CONFIG_OFF + off);
}

u16 virtio_config_read16(struct virtio_dev *d, u32 off) {
    if (d->modern) {
        return mm_rd16(d->device_cfg, off);
    }
    return vp_rd16(d, VPCI_CONFIG_OFF + off);
}

u32 virtio_config_read32(struct virtio_dev *d, u32 off) {
    if (d->modern) {
        return mm_rd32(d->device_cfg, off);
    }
    return vp_rd32(d, VPCI_CONFIG_OFF + off);
}

u64 virtio_config_read64(struct virtio_dev *d, u32 off) {
    u32 lo = virtio_config_read32(d, off);
    u32 hi = virtio_config_read32(d, off + 4);
    return (u64)lo | ((u64)hi << 32);
}

void virtio_config_write8(struct virtio_dev *d, u32 off, u8 val) {
    if (d->modern) {
        mm_wr8(d->device_cfg, off, val);
    } else {
        vp_wr8(d, VPCI_CONFIG_OFF + off, val);
    }
}

void virtio_config_write16(struct virtio_dev *d, u32 off, u16 val) {
    if (d->modern) {
        mm_wr16(d->device_cfg, off, val);
    } else {
        vp_wr16(d, VPCI_CONFIG_OFF + off, val);
    }
}

void virtio_config_write32(struct virtio_dev *d, u32 off, u32 val) {
    if (d->modern) {
        mm_wr32(d->device_cfg, off, val);
    } else {
        vp_wr32(d, VPCI_CONFIG_OFF + off, val);
    }
}

/* ------------------------------------------------------------------ */
/* Status                                                              */
/* ------------------------------------------------------------------ */

static void virtio_set_status(struct virtio_dev *d, u8 status) {
    if (d->modern) {
        mm_wr8(d->common, VPC_STATUS, status);
    } else {
        vp_wr8(d, VPCI_STATUS, status);
    }
}

static u8 virtio_get_status(struct virtio_dev *d) {
    if (d->modern) {
        return mm_rd8(d->common, VPC_STATUS);
    }
    return vp_rd8(d, VPCI_STATUS);
}

static int virtio_reset(struct virtio_dev *d) {
    virtio_set_status(d, 0);
    for (u32 spun = 0; spun < VIRTIO_SPIN_LIMIT; spun++) {
        if (virtio_get_status(d) == 0) {
            return 0;
        }
        go_cpu_relax();
    }
    printf("virtio: device did not reset\n");
    return -1;
}

static int virtio_ack_features(struct virtio_dev *d, u64 want) {
    u8 status = virtio_get_status(d);
    status |= VIRTIO_S_ACKNOWLEDGE;
    virtio_set_status(d, status);
    status |= VIRTIO_S_DRIVER;
    virtio_set_status(d, status);

    u64 features = d->features & want;
    if (d->modern) {
        mm_wr32(d->common, VPC_GUEST_FEATURE_SELECT, 0);
        mm_wr32(d->common, VPC_GUEST_FEATURE, (u32)(features & 0xffffffffu));
        mm_wr32(d->common, VPC_GUEST_FEATURE_SELECT, 1);
        mm_wr32(d->common, VPC_GUEST_FEATURE, (u32)(features >> 32));
    } else {
        vp_wr32(d, VPCI_GUEST_FEATURES, (u32)features);
    }

    status |= VIRTIO_S_FEATURES_OK;
    virtio_set_status(d, status);
    if ((virtio_get_status(d) & VIRTIO_S_FEATURES_OK) == 0) {
        printf("virtio: FEATURES_OK rejected (device features 0x%llx)\n",
               (unsigned long long)d->features);
        virtio_set_status(d, VIRTIO_S_FAILED);
        return -1;
    }
    return 0;
}

void virtio_dev_start(struct virtio_dev *d) {
    u8 status = virtio_get_status(d);
    virtio_set_status(d, (u8)(status | VIRTIO_S_DRIVER_OK));
}

/* ------------------------------------------------------------------ */
/* PCI capability parsing (pure: works on a 256-byte config copy)      */
/* ------------------------------------------------------------------ */

static bool vp_find_cap_cfg(const u8 *cfg, u32 type, u8 *bar_out,
                            u32 *off_out, u32 *len_out, u32 *mult_out) {
    u32 ptr = (u32)cfg[0x34] & ~3u;
    for (int guard = 0; ptr != 0 && ptr <= 0xf0 && guard < 48; guard++) {
        if (cfg[ptr] == PCI_CAP_ID_VNDR && cfg[ptr + 3] == type) {
            *bar_out = cfg[ptr + 4];
            *off_out = (u32)cfg[ptr + 8] | ((u32)cfg[ptr + 9] << 8) |
                       ((u32)cfg[ptr + 10] << 16) | ((u32)cfg[ptr + 11] << 24);
            *len_out = (u32)cfg[ptr + 12] | ((u32)cfg[ptr + 13] << 8) |
                       ((u32)cfg[ptr + 14] << 16) | ((u32)cfg[ptr + 15] << 24);
            *mult_out = 0;
            if (type == VPCI_CAP_NOTIFY_CFG && ptr + 20 <= 255) {
                *mult_out = (u32)cfg[ptr + 16] | ((u32)cfg[ptr + 17] << 8) |
                            ((u32)cfg[ptr + 18] << 16) |
                            ((u32)cfg[ptr + 19] << 24);
            }
            return true;
        }
        ptr = (u32)cfg[ptr + 1] & ~3u;
    }
    return false;
}

/* Map a PCI BAR once per device and return its kernel base. */
static volatile u8 *virtio_map_bar(struct virtio_dev *d, u8 bar) {
    if (bar >= 6) {
        return 0;
    }
    if (d->bar_map[bar] != 0) {
        return (volatile u8 *)d->bar_map[bar];
    }
    uintptr_t phys = pci_bar_phys(d->pci, bar);
    if (phys == 0) {
        return 0;
    }
    uintptr_t virt = vmm_map_mmio((phys_addr_t)phys, VPCI_MMIO_MAP_SIZE);
    if (virt == 0) {
        return 0;
    }
    d->bar_map[bar] = virt;
    return (volatile u8 *)virt;
}

/* Modern per-queue MSI-X handler: just wake waiters. */
static void virtio_queue_irq(u32 irq, struct interrupt_frame *frame,
                             void *arg) {
    (void)irq;
    (void)frame;
    struct vring *v = (struct vring *)arg;
    if (sched_ready()) {
        sem_up(&v->done_sem);
    }
}

/* Legacy INTx handler: reading the ISR register clears it; wake all
 * queue waiters (they re-check their own used rings). */
static void virtio_legacy_irq(u32 irq, struct interrupt_frame *frame,
                              void *arg) {
    (void)irq;
    (void)frame;
    struct virtio_dev *d = (struct virtio_dev *)arg;
    (void)vp_rd8(d, VPCI_ISR);
    if (!sched_ready()) {
        return;
    }
    for (u32 i = 0; i < VIRTIO_MAX_QUEUES; i++) {
        if (d->vrings[i].valid && d->vrings[i].sem_ready) {
            sem_up(&d->vrings[i].done_sem);
        }
    }
}

static void virtio_enable_intx(struct pci_device *pci) {
    u16 cmd = pci_config_read16(pci->bus, pci->slot, pci->func, 0x04);
    cmd &= (u16)~(1u << 10);
    pci_config_write16(pci->bus, pci->slot, pci->func, 0x04, cmd);
}

static int virtio_modern_init(struct virtio_dev *d, u64 want_features) {
    u8 cfg[256];
    for (u32 i = 0; i < sizeof(cfg); i++) {
        cfg[i] = pci_config_read8(d->pci->bus, d->pci->slot, d->pci->func,
                                  (u8)i);
    }
    u8 bar_common = 0, bar_notify = 0, bar_device = 0;
    u32 off_common = 0, off_notify = 0, off_device = 0;
    u32 len_common = 0, len_notify = 0, len_device = 0, mult = 0;
    if (!vp_find_cap_cfg(cfg, VPCI_CAP_COMMON_CFG, &bar_common, &off_common,
                         &len_common, &mult) ||
        !vp_find_cap_cfg(cfg, VPCI_CAP_NOTIFY_CFG, &bar_notify, &off_notify,
                         &len_notify, &mult) ||
        !vp_find_cap_cfg(cfg, VPCI_CAP_DEVICE_CFG, &bar_device, &off_device,
                         &len_device, &mult)) {
        printf("virtio: modern capabilities incomplete\n");
        return -1;
    }
    d->notify_mult = mult;
    volatile u8 *base_common = virtio_map_bar(d, bar_common);
    volatile u8 *base_notify = virtio_map_bar(d, bar_notify);
    volatile u8 *base_device = virtio_map_bar(d, bar_device);
    if (base_common == 0 || base_notify == 0 || base_device == 0) {
        printf("virtio: modern BAR mapping failed\n");
        return -1;
    }
    d->common = base_common + off_common;
    d->notify = base_notify + off_notify;
    d->device_cfg = base_device + off_device;
    d->modern = true;

    if (virtio_reset(d) != 0) {
        return -1;
    }
    /* No interrupts: config vector = NO_VECTOR. */
    mm_wr16(d->common, VPC_MSIX_CONFIG, (u16)VIRTIO_MSI_NO_VECTOR);

    mm_wr32(d->common, VPC_DEVICE_FEATURE_SELECT, 0);
    u32 flo = mm_rd32(d->common, VPC_DEVICE_FEATURE);
    mm_wr32(d->common, VPC_DEVICE_FEATURE_SELECT, 1);
    u32 fhi = mm_rd32(d->common, VPC_DEVICE_FEATURE);
    d->features = (u64)flo | ((u64)fhi << 32);
    if ((d->features & VIRTIO_F_VERSION_1) == 0) {
        printf("virtio: modern device without VERSION_1\n");
        return -1;
    }
    if (virtio_ack_features(d, want_features) != 0) {
        return -1;
    }
    /* MSI-X: entry 0 = config (left masked), 1..N = queues (armed in
     * vring_init).  Failure just leaves the device polled. */
    if (pci_msix_enable(d->pci, VIRTIO_MAX_QUEUES + 1, d->msix_vectors,
                        &d->msix_nvec) == 0) {
        d->irqs_on = true;
        mm_wr16(d->common, VPC_MSIX_CONFIG, 0);
        printf("virtio: MSI-X enabled (%u vectors)\n", d->msix_nvec);
    }
    return 0;
}

static int virtio_legacy_init(struct virtio_dev *d, u64 want_features) {
    d->io_base = (u16)(d->pci->bar[0] & ~3u);
    if (d->io_base == 0) {
        return -1;
    }
    pci_enable_io(d->pci);
    if (virtio_reset(d) != 0) {
        return -1;
    }
    d->features = vp_rd32(d, VPCI_HOST_FEATURES);
    if (virtio_ack_features(d, want_features) != 0) {
        return -1;
    }
    /* Legacy INTx: route the pin through the IOAPIC (active-low,
     * level).  If the firmware-programmed line is wrong this simply
     * never fires — confined waits keep a timed re-poll fallback. */
    if (d->pci->irq_pin != 0 && d->pci->irq_line != 0 &&
        (u32)d->pci->irq_line < IRQ_COUNT) {
        u32 irq = d->pci->irq_line;
        ioapic_set_gsi(irq, IRQ_BASE + irq, 0, true, true);
        if (irq_install(irq, virtio_legacy_irq, d) == 0) {
            virtio_enable_intx(d->pci);
            d->irqs_on = true;
            printf("virtio: legacy INTx on irq %u\n", irq);
        }
    }
    return 0;
}

int virtio_dev_init(struct virtio_dev *d, struct pci_device *pci,
                    u64 want_features) {
    memset(d, 0, sizeof(*d));
    d->pci = pci;
    pci_enable_bus_master(pci);
    pci_disable_interrupts(pci); /* polled rings */

    if (pci->bar_io[0]) {
        return virtio_legacy_init(d, want_features);
    }
    return virtio_modern_init(d, want_features);
}

/* ------------------------------------------------------------------ */
/* Vring setup                                                         */
/* ------------------------------------------------------------------ */

/* Total ring bytes for num descriptors (legacy/modern layout). */
static u32 vring_bytes(u32 num) {
    u32 desc_bytes = num * 16u;
    u32 avail_bytes = 4u + 2u * num + 2u;
    u32 used_off = (desc_bytes + avail_bytes + 3u) & ~3u;
    return used_off + 4u + 8u * num + 2u;
}

int vring_init(struct virtio_dev *d, u32 qidx, u32 want_num) {
    if (qidx >= VIRTIO_MAX_QUEUES) {
        return -1;
    }
    struct vring *v = &d->vrings[qidx];

    u32 dev_num;
    if (d->modern) {
        mm_wr16(d->common, VPC_QUEUE_SELECT, (u16)qidx);
        dev_num = mm_rd16(d->common, VPC_QUEUE_SIZE);
    } else {
        vp_wr16(d, VPCI_QUEUE_SEL, (u16)qidx);
        dev_num = vp_rd16(d, VPCI_QUEUE_NUM);
    }
    if (dev_num == 0) {
        printf("virtio: queue %u not present\n", qidx);
        return -1;
    }
    u32 num = dev_num < want_num ? dev_num : want_num;

    u32 bytes = vring_bytes(num);
    u32 pages = (bytes + PAGE_SIZE_4K - 1) / PAGE_SIZE_4K;
    uintptr_t phys = pmm_alloc_contig(pages, 1);
    if (phys == 0) {
        printf("virtio: queue %u allocation failed\n", qidx);
        return -1;
    }
    void *base = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    memset(base, 0, (size_t)pages * PAGE_SIZE_4K);

    memset(v, 0, sizeof(*v));
    v->base = base;
    v->phys = phys;
    v->num = num;
    v->desc = (struct virtio_ring_desc *)base;
    v->avail_flags = (volatile u16 *)((u8 *)base + num * 16u);
    v->avail_idx_p = v->avail_flags + 1;
    v->avail_ring = v->avail_flags + 2;
    u32 used_off = (num * 16u + 4u + 2u * num + 2u + 3u) & ~3u;
    v->used = (volatile struct virtio_used *)((u8 *)base + used_off);
    v->avail_idx = 0;
    v->last_used = 0;
    v->free_head = 0;
    for (u32 i = 0; i < num; i++) {
        v->desc[i].next = (u16)(i + 1);
        v->desc[i].flags = 0;
        v->desc[i].len = 0;
        v->desc[i].addr = 0;
    }
    v->valid = true;
    sem_init(&v->done_sem, 0);
    v->sem_ready = true;

    fence();
    if (d->modern) {
        u64 desc_addr = (u64)phys;
        u64 avail_addr = (u64)phys + num * 16u;
        u64 used_addr = (u64)phys + used_off;
        mm_wr16(d->common, VPC_QUEUE_SELECT, (u16)qidx);
        mm_wr16(d->common, VPC_QUEUE_SIZE, (u16)num);
        u16 vec_idx = (u16)VIRTIO_MSI_NO_VECTOR;
        if (d->irqs_on && d->msix_nvec > qidx + 1) {
            vec_idx = (u16)(qidx + 1);
            v->msix_vec = d->msix_vectors[qidx + 1];
        }
        mm_wr16(d->common, VPC_QUEUE_MSIX_VECTOR, vec_idx);
        mm_wr32(d->common, VPC_QUEUE_DESC_LO, (u32)desc_addr);
        mm_wr32(d->common, VPC_QUEUE_DESC_HI, (u32)(desc_addr >> 32));
        mm_wr32(d->common, VPC_QUEUE_AVAIL_LO, (u32)avail_addr);
        mm_wr32(d->common, VPC_QUEUE_AVAIL_HI, (u32)(avail_addr >> 32));
        mm_wr32(d->common, VPC_QUEUE_USED_LO, (u32)used_addr);
        mm_wr32(d->common, VPC_QUEUE_USED_HI, (u32)(used_addr >> 32));
        v->notify_off = (u32)mm_rd16(d->common, VPC_QUEUE_NOTIFY_OFF) *
                        d->notify_mult;
        mm_wr16(d->common, VPC_QUEUE_ENABLE, 1);
        if (v->msix_vec != 0 &&
            irq_install(v->msix_vec - IRQ_BASE, virtio_queue_irq, v) == 0) {
            pci_msix_unmask(d->pci, qidx + 1);
        }
    } else {
        vp_wr16(d, VPCI_QUEUE_SEL, (u16)qidx);
        vp_wr32(d, VPCI_QUEUE_PFN, (u32)(phys >> 12));
    }
    printf("virtio: queue %u: %u descriptors (%u pages, %s)\n", qidx, num,
           pages, d->modern ? "modern" : "legacy");
    return 0;
}

u16 vring_alloc_desc(struct vring *v) {
    if (v->free_head >= v->num) {
        return 0xffffu;
    }
    u16 idx = v->free_head;
    v->free_head = v->desc[idx].next;
    v->desc[idx].next = 0;
    v->desc[idx].flags = 0;
    return idx;
}

void vring_free_chain(struct vring *v, u16 head) {
    if (head >= v->num) {
        return;
    }
    u16 idx = head;
    while ((v->desc[idx].flags & VRING_DESC_F_NEXT) != 0) {
        idx = v->desc[idx].next;
    }
    v->desc[idx].next = v->free_head;
    v->free_head = head;
}

void vring_push(struct virtio_dev *d, u32 qidx, struct vring *v, u16 head) {
    v->avail_ring[v->avail_idx % v->num] = head;
    fence();
    v->avail_idx++;
    *v->avail_idx_p = v->avail_idx;
    fence();
    if (d->modern) {
        *(volatile u16 *)((u8 *)d->notify + v->notify_off) = (u16)qidx;
    } else {
        vp_wr16(d, VPCI_QUEUE_NOTIFY, (u16)qidx);
    }
}

bool vring_poll_used(struct vring *v, u32 *id_out, u32 *len_out) {
    fence();
    u16 idx = v->used->idx;
    if (idx == v->last_used) {
        return false;
    }
    struct virtio_used_entry e = v->used->ring[v->last_used % v->num];
    fence();
    v->last_used++;
    if (id_out != 0) {
        *id_out = e.id;
    }
    if (len_out != 0) {
        *len_out = e.len;
    }
    return true;
}

bool virtio_wait_step(struct virtio_dev *d, u32 qidx) {
    if (qidx >= VIRTIO_MAX_QUEUES) {
        return false;
    }
    struct vring *v = &d->vrings[qidx];
    if (!v->valid) {
        return false;
    }
    fence();
    if (v->used->idx != v->last_used) {
        return true;
    }
    if (d->irqs_on && v->sem_ready && sched_ready()) {
        (void)sem_down_timeout(&v->done_sem, 2);
    } else {
        for (u32 i = 0; i < 2000; i++) {
            go_cpu_relax();
        }
    }
    fence();
    return v->used->idx != v->last_used;
}
