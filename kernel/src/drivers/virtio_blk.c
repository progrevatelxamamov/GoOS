/*
 * virtio-blk over legacy virtio-pci: single request queue, one
 * outstanding request at a time (header + data + status descriptor
 * chain), polled completion.  Requests are chunked to 64 KiB DMA
 * buffers and registered with the block layer as vblkN.
 *
 * The sector field in requests is in 512-byte units (spec) even
 * when blk_size differs; capacity from the device config is also
 * counted in 512-byte sectors.
 */

#include <drivers/virtio_blk.h>
#include <drivers/virtio.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <disk.h>

#define VBLK_T_IN  0u
#define VBLK_T_OUT 1u

#define VBLK_QUEUE_COUNT 128u
#define VBLK_DATA_PAGES  16u /* 64 KiB */
#define VBLK_MAX_DEVS    2
#define VBLK_SPIN_LIMIT  50000000u

/* Device config offsets. */
#define VBLK_CFG_CAPACITY 0u
#define VBLK_CFG_BLK_SIZE 20u

struct vblk_outhdr {
    u32 type;
    u32 ioprio;
    u64 sector; /* in 512-byte units */
} GOPACKED;

struct vblk_dev {
    struct virtio_dev vd;
    void *hdr_buf;
    uintptr_t hdr_phys;
    void *data_buf;
    uintptr_t data_phys;
    u32 blk_size;
    u64 sectors; /* in blk_size units */
    volatile u32 lock;
    bool used;
    unsigned index;
};

static struct vblk_dev vblk_devs[VBLK_MAX_DEVS];
static u32 vblk_count;
static u32 vblk_disk_count;

static void vblk_lock(struct vblk_dev *d) {
    while (__atomic_exchange_n(&d->lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        go_cpu_relax();
    }
}

static void vblk_unlock(struct vblk_dev *d) {
    __atomic_store_n(&d->lock, 0u, __ATOMIC_RELEASE);
}

static void *vblk_alloc_pages(u32 pages, uintptr_t *phys_out) {
    uintptr_t phys = pmm_alloc_contig(pages, 1);
    if (phys == 0) {
        return 0;
    }
    void *virt = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    memset(virt, 0, (size_t)pages * PAGE_SIZE_4K);
    *phys_out = phys;
    return virt;
}

/* One request.  Data staged through d->data_buf (filled by caller
 * for OUT, copied out by caller for IN).  Caller context: any. */
static int vblk_request(struct vblk_dev *d, u32 type, u64 sector512,
                        u32 bytes, bool is_write) {
    struct vring *vq = &d->vd.vrings[0];
    vblk_lock(d);

    struct vblk_outhdr *hdr = (struct vblk_outhdr *)d->hdr_buf;
    u8 *status = (u8 *)d->hdr_buf + 256;
    hdr->type = type;
    hdr->ioprio = 0;
    hdr->sector = sector512;
    *status = 0xff;

    u16 d0 = vring_alloc_desc(vq);
    u16 d1 = vring_alloc_desc(vq);
    u16 d2 = vring_alloc_desc(vq);
    if (d0 == 0xffffu || d1 == 0xffffu || d2 == 0xffffu) {
        vblk_unlock(d);
        return -1;
    }
    struct virtio_ring_desc *desc = vq->desc;
    desc[d0].addr = (u64)d->hdr_phys;
    desc[d0].len = sizeof(*hdr);
    desc[d0].flags = VRING_DESC_F_NEXT;
    desc[d0].next = d1;

    desc[d1].addr = (u64)d->data_phys;
    desc[d1].len = bytes;
    desc[d1].flags = VRING_DESC_F_NEXT | (is_write ? 0u : VRING_DESC_F_WRITE);
    desc[d1].next = d2;

    desc[d2].addr = (u64)(d->hdr_phys + 256);
    desc[d2].len = 1;
    desc[d2].flags = VRING_DESC_F_WRITE;
    desc[d2].next = 0;

    fence();
    vring_push(&d->vd, 0, vq, d0);

    bool done = false;
    if (d->vd.irqs_on && sched_ready()) {
        for (u32 iter = 0; iter < 1000 && !done; iter++) {
            u32 id = 0;
            if (vring_poll_used(vq, &id, 0)) {
                if (id == d0) {
                    done = true;
                }
            } else {
                (void)virtio_wait_step(&d->vd, 0);
            }
        }
    } else {
        for (u32 spun = 0; spun < VBLK_SPIN_LIMIT && !done; spun++) {
            u32 id = 0;
            if (vring_poll_used(vq, &id, 0)) {
                if (id == d0) {
                    done = true;
                }
            } else {
                go_cpu_relax();
            }
        }
    }
    vring_free_chain(vq, d0);
    int ok = (done && *status == 0) ? 0 : -1;
    vblk_unlock(d);
    return ok;
}

static int vblk_disk_read(void *priv, u64 lba, u32 count, void *buf) {
    struct vblk_dev *d = (struct vblk_dev *)priv;
    u8 *out = (u8 *)buf;
    u32 bs = d->blk_size;
    u32 per_op = (VBLK_DATA_PAGES * PAGE_SIZE_4K) / bs;
    if (per_op == 0) {
        return -1;
    }
    while (count != 0) {
        u32 chunk = count < per_op ? count : per_op;
        u64 sector512 = (lba * (u64)bs) / 512u;
        if (vblk_request(d, VBLK_T_IN, sector512, chunk * bs, false) != 0) {
            return -1;
        }
        memcpy(out, d->data_buf, (size_t)chunk * bs);
        out += (size_t)chunk * bs;
        lba += chunk;
        count -= chunk;
    }
    return 0;
}

static int vblk_disk_write(void *priv, u64 lba, u32 count, const void *buf) {
    struct vblk_dev *d = (struct vblk_dev *)priv;
    const u8 *in = (const u8 *)buf;
    u32 bs = d->blk_size;
    u32 per_op = (VBLK_DATA_PAGES * PAGE_SIZE_4K) / bs;
    if (per_op == 0) {
        return -1;
    }
    while (count != 0) {
        u32 chunk = count < per_op ? count : per_op;
        memcpy(d->data_buf, in, (size_t)chunk * bs);
        u64 sector512 = (lba * (u64)bs) / 512u;
        if (vblk_request(d, VBLK_T_OUT, sector512, chunk * bs, true) != 0) {
            return -1;
        }
        in += (size_t)chunk * bs;
        lba += chunk;
        count -= chunk;
    }
    return 0;
}

static int vblk_probe(struct pci_device *dev) {
    if (dev->device != 0x1001 && dev->device != 0x1042) {
        return -1; /* not a block device (legacy 0x1001 / modern 0x1042) */
    }
    if (vblk_count >= VBLK_MAX_DEVS) {
        return -1;
    }
    struct vblk_dev *d = &vblk_devs[vblk_count];
    memset(d, 0, sizeof(*d));
    d->index = vblk_count;

    if (virtio_dev_init(&d->vd, dev, VIRTIO_F_VERSION_1) != 0) {
        return -1;
    }
    if (vring_init(&d->vd, 0, VBLK_QUEUE_COUNT) != 0) {
        return -1;
    }
    d->hdr_buf = vblk_alloc_pages(1, &d->hdr_phys);
    d->data_buf = vblk_alloc_pages(VBLK_DATA_PAGES, &d->data_phys);
    if (d->hdr_buf == 0 || d->data_buf == 0) {
        printf("virtio-blk: DMA buffer allocation failed\n");
        return -1;
    }

    u64 capacity512 = virtio_config_read64(&d->vd, VBLK_CFG_CAPACITY);
    d->blk_size = virtio_config_read32(&d->vd, VBLK_CFG_BLK_SIZE);
    if (d->blk_size == 0) {
        d->blk_size = 512;
    }
    d->sectors = (capacity512 * 512u) / d->blk_size;

    virtio_dev_start(&d->vd);

    char name[16];
    snprintf(name, sizeof(name), "vblk%u", vblk_disk_count++);
    if (disk_add(name, d->sectors, d->blk_size, d, vblk_disk_read,
                 vblk_disk_write) == 0) {
        printf("virtio-blk: %s (%llu sectors x %u B)\n", name,
               (unsigned long long)d->sectors, d->blk_size);
    } else {
        printf("virtio-blk: disk_add failed\n");
        return -1;
    }
    d->used = true;
    vblk_count++;
    return 0;
}

static struct pci_driver vblk_driver = {
    .name = "virtio-blk",
    .vendor = 0x1af4,
    .device = 0, /* wildcard: probe validates 0x1001/0x1042 */
    .probe = vblk_probe,
};

void virtio_blk_driver_init(void) {
    pci_register_driver(&vblk_driver);
}
