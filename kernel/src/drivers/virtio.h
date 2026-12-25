/* virtio-pci core: legacy I/O BAR transport and modern MMIO
 * (capability-based) transport behind one split-vring API.
 * Feature/status negotiation and queue setup branch internally;
 * callers just see rings and a device config address space. */
#ifndef GOOS_DRIVERS_VIRTIO_H
#define GOOS_DRIVERS_VIRTIO_H

#include <base.h>
#include <pci.h>
#include <sched.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Legacy I/O BAR offsets (uapi virtio_pci.h). */
#define VPCI_HOST_FEATURES  0u
#define VPCI_GUEST_FEATURES 4u
#define VPCI_QUEUE_PFN      8u
#define VPCI_QUEUE_NUM      12u
#define VPCI_QUEUE_SEL      14u
#define VPCI_QUEUE_NOTIFY   16u
#define VPCI_STATUS         18u
#define VPCI_ISR            19u
#define VPCI_CONFIG_OFF     20u /* no MSI-X in legacy mode */

/* Device status bits (virtio_config.h). */
#define VIRTIO_S_ACKNOWLEDGE 1u
#define VIRTIO_S_DRIVER      2u
#define VIRTIO_S_DRIVER_OK   4u
#define VIRTIO_S_FEATURES_OK 8u
#define VIRTIO_S_FAILED      128u

/* Feature bit 32: modern interface, mandatory there. */
#define VIRTIO_F_VERSION_1   (1ULL << 32)

/* Split vring descriptor flags. */
#define VRING_DESC_F_NEXT  1u
#define VRING_DESC_F_WRITE 2u

#define VIRTIO_MAX_QUEUES 8

struct virtio_ring_desc {
    u64 addr;
    u32 len;
    u16 flags;
    u16 next;
} GOPACKED;

struct virtio_used_entry {
    u32 id;
    u32 len;
} GOPACKED;

struct virtio_used {
    u16 flags;
    u16 idx;
    struct virtio_used_entry ring[];
} GOPACKED;

struct vring {
    void *base;
    uintptr_t phys;
    u32 num;
    struct virtio_ring_desc *desc;
    volatile u16 *avail_flags;
    volatile u16 *avail_idx_p;
    volatile u16 *avail_ring;
    volatile struct virtio_used *used;
    u16 avail_idx;     /* local copy of the next avail slot counter */
    u16 last_used;     /* next used entry to consume */
    u16 free_head;
    u32 notify_off; /* modern: byte offset into the notify BAR */
    bool valid;
    struct semaphore done_sem; /* posted by the queue ISR */
    bool sem_ready;
    u32 msix_vec; /* IDT vector for this queue (modern), 0 = none */
};

struct virtio_dev {
    struct pci_device *pci;
    u16 io_base; /* legacy */
    bool modern;
    volatile u8 *common;      /* modern common cfg */
    volatile u8 *notify;      /* modern notify BAR base */
    volatile u8 *device_cfg;  /* modern device config */
    u32 notify_mult;
    uintptr_t bar_map[6];     /* cached MMIO BAR mappings */
    u64 features;
    bool irqs_on; /* MSI-X (modern) or INTx (legacy) armed */
    u32 msix_vectors[VIRTIO_MAX_QUEUES + 1]; /* [0]=config, [i+1]=queue i */
    u32 msix_nvec;
    struct vring vrings[VIRTIO_MAX_QUEUES];
};

/* Reset + ACKNOWLEDGE + DRIVER + guest features + FEATURES_OK.
 * want_features is ANDed with the device features.  Queues and
 * DRIVER_OK come afterwards (vring_init_group + virtio_dev_start). */
int virtio_dev_init(struct virtio_dev *d, struct pci_device *pci,
                    u64 want_features);
void virtio_dev_start(struct virtio_dev *d);

/* Select queue qidx, size = min(device queue size, want_num), allocate
 * the ring in DMA pages and program its PFN.  Returns 0 on success. */
int vring_init(struct virtio_dev *d, u32 qidx, u32 want_num);

/* Device-specific configuration space (I/O BAR + VPCI_CONFIG_OFF). */
u8 virtio_config_read8(struct virtio_dev *d, u32 off);
u16 virtio_config_read16(struct virtio_dev *d, u32 off);
u32 virtio_config_read32(struct virtio_dev *d, u32 off);
u64 virtio_config_read64(struct virtio_dev *d, u32 off);
void virtio_config_write8(struct virtio_dev *d, u32 off, u8 val);
void virtio_config_write16(struct virtio_dev *d, u32 off, u16 val);
void virtio_config_write32(struct virtio_dev *d, u32 off, u32 val);

/* Descriptor pool. */
u16 vring_alloc_desc(struct vring *v);
void vring_free_chain(struct vring *v, u16 head);

/* Publish a prepared descriptor chain and notify the device. */
void vring_push(struct virtio_dev *d, u32 qidx, struct vring *v, u16 head);

/* If the device consumed an entry, report its head descriptor id and
 * written length.  Entries arrive in order. */
bool vring_poll_used(struct vring *v, u32 *id_out, u32 *len_out);

/* Wait one step for a used entry on qidx: instant if one is ready,
 * otherwise block on the queue semaphore (irq mode, 2 ms re-poll
 * fallback) or spin briefly (polled mode).  Returns availability. */
bool virtio_wait_step(struct virtio_dev *d, u32 qidx);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_VIRTIO_H */
