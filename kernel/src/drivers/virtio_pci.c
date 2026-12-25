/*
 * Legacy virtio-pci core (see virtio.h).  Register offsets and the
 * PFN programming model follow the virtio spec's legacy interface
 * (cross-checked with Linux include/uapi/linux/virtio_pci.h):
 * the whole vring lives in page-aligned DMA memory; the queue
 * address register takes phys >> 12.
 *
 * Ring layout inside the allocation:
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

#define VIRTIO_SPIN_LIMIT 20000000u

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

u8 virtio_config_read8(struct virtio_dev *d, u32 off) {
    return vp_rd8(d, VPCI_CONFIG_OFF + off);
}

u16 virtio_config_read16(struct virtio_dev *d, u32 off) {
    return vp_rd16(d, VPCI_CONFIG_OFF + off);
}

u32 virtio_config_read32(struct virtio_dev *d, u32 off) {
    return vp_rd32(d, VPCI_CONFIG_OFF + off);
}

u64 virtio_config_read64(struct virtio_dev *d, u32 off) {
    u32 lo = vp_rd32(d, VPCI_CONFIG_OFF + off);
    u32 hi = vp_rd32(d, VPCI_CONFIG_OFF + off + 4);
    return (u64)lo | ((u64)hi << 32);
}

static void virtio_set_status(struct virtio_dev *d, u8 status) {
    vp_wr8(d, VPCI_STATUS, status);
}

static u8 virtio_get_status(struct virtio_dev *d) {
    return vp_rd8(d, VPCI_STATUS);
}

int virtio_dev_init(struct virtio_dev *d, struct pci_device *pci,
                    u32 want_features) {
    memset(d, 0, sizeof(*d));
    d->pci = pci;

    if (!pci->bar_io[0]) {
        printf("virtio: device %02x:%02x.%x has no I/O BAR (modern-only?)\n",
               pci->bus, pci->slot, pci->func);
        return -1;
    }
    d->io_base = (u16)(pci->bar[0] & ~3u);
    if (d->io_base == 0) {
        return -1;
    }
    pci_enable_io(pci);
    pci_enable_bus_master(pci);
    pci_disable_interrupts(pci); /* polled rings */

    /* Reset, then ACKNOWLEDGE + DRIVER. */
    virtio_set_status(d, 0);
    for (u32 spun = 0; spun < VIRTIO_SPIN_LIMIT; spun++) {
        if (virtio_get_status(d) == 0) {
            break;
        }
        go_cpu_relax();
    }
    if (virtio_get_status(d) != 0) {
        printf("virtio: device did not reset\n");
        return -1;
    }
    u8 status = virtio_get_status(d);
    status |= VIRTIO_S_ACKNOWLEDGE;
    virtio_set_status(d, status);
    status |= VIRTIO_S_DRIVER;
    virtio_set_status(d, status);

    d->features = vp_rd32(d, VPCI_HOST_FEATURES);
    u32 features = d->features & want_features;
    vp_wr32(d, VPCI_GUEST_FEATURES, features);

    status |= VIRTIO_S_FEATURES_OK;
    virtio_set_status(d, status);
    if ((virtio_get_status(d) & VIRTIO_S_FEATURES_OK) == 0) {
        printf("virtio: FEATURES_OK rejected (device=0x%x)\n", d->features);
        virtio_set_status(d, VIRTIO_S_FAILED);
        return -1;
    }
    return 0;
}

void virtio_dev_start(struct virtio_dev *d) {
    u8 status = virtio_get_status(d);
    virtio_set_status(d, (u8)(status | VIRTIO_S_DRIVER_OK));
}

/* Total ring bytes for num descriptors (legacy layout). */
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

    vp_wr16(d, VPCI_QUEUE_SEL, (u16)qidx);
    u32 dev_num = vp_rd16(d, VPCI_QUEUE_NUM);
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

    fence();
    vp_wr16(d, VPCI_QUEUE_SEL, (u16)qidx);
    vp_wr32(d, VPCI_QUEUE_PFN, (u32)(phys >> 12));
    printf("virtio: queue %u: %u descriptors (%u pages)\n", qidx, num, pages);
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
    vp_wr16(d, VPCI_QUEUE_NOTIFY, (u16)qidx);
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
