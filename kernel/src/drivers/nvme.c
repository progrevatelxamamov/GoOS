/*
 * NVMe block device driver.
 *
 * Up to NVME_MAX_IO_QUEUES I/O queue pairs (as many as MSI-X vectors
 * allow; queue 0/admin keeps entry 0, IO queue i is picked by the
 * submitting CPU).  Completions are polled during probing and switch
 * to per-queue MSI-X/MSI interrupts afterwards (the CQ wait in
 * nvme_submit blocks on the queue semaphore with a timed re-poll
 * fallback):
 *   - controller reset and admin queue bring-up
 *   - Identify Controller / Identify Namespace
 *   - Create I/O Completion + Submission queue pairs
 *   - sector read/write through a physically contiguous bounce buffer
 *     (two pages, so PRP2 points at the second page)
 *
 * The device is registered with the block layer in disk.c and can be used
 * by fatfs (disk glue) and lwext4.
 */

#include <drivers/nvme.h>
#include <disk.h>
#include <pci.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <compiler.h>
#include <sched.h>
#include <arch/x86/interrupt.h>

/* Controller registers (offsets from BAR0). */
#define NVME_REG_CAP_LO   0x00
#define NVME_REG_CAP_HI   0x04
#define NVME_REG_CC       0x14
#define NVME_REG_CSTS     0x1c
#define NVME_REG_AQA      0x24
#define NVME_REG_ASQ_LO   0x28
#define NVME_REG_ASQ_HI   0x2c
#define NVME_REG_ACQ_LO   0x30
#define NVME_REG_ACQ_HI   0x34
#define NVME_REG_DB_BASE  0x1000

#define NVME_CC_EN        (1u << 0)
#define NVME_CC_CSS       (0u << 4)   /* NVM command set */
#define NVME_CC_IOSQES(v) (((u32)(v)) << 16)
#define NVME_CC_IOCQES(v) (((u32)(v)) << 20)
#define NVME_CSTS_RDY     (1u << 0)

#define NVME_ADMIN_QSIZE  64
#define NVME_IO_QSIZE     64
#define NVME_MAX_IO_QUEUES 8   /* IO queue pairs (plus admin) */
#define NVME_PAGE_SIZE    4096
#define NVME_BOUNCE_PAGES 2
#define NVME_MAX_CTRLS    4
#define NVME_POLL_LIMIT   200000000u

struct nvme_queue {
    volatile u32 *sq;         /* submission entries: 16 dwords each */
    volatile u32 *cq;         /* completion entries: 4 dwords each */
    u32 qsize;
    u32 sq_tail;
    u32 cq_head;
    u32 cq_phase;
    u16 cid_next;
    u32 qid;                  /* 0 = admin, 1..N = IO pair */
    struct semaphore cq_sem;  /* posted by this queue's ISR */
    struct semaphore xfer_sem; /* serializes xfers (bounce buffer) */
    uintptr_t bounce_phys;    /* IO queues only */
    void *bounce_virt;
};

struct nvme_ctrl {
    struct pci_device *dev;
    volatile u8 *mmio;
    u32 dstrd;
    u32 nsid;
    u64 ns_size;              /* in logical blocks */
    u32 block_size;
    struct nvme_queue admin_q;
    struct nvme_queue io_qs[NVME_MAX_IO_QUEUES];
    u32 io_count;             /* IO queue pairs successfully created */
    bool used;

    bool irqs_on;
    bool msix;
    u32 nvec;                          /* interrupt vectors allocated */
    u32 vectors[NVME_MAX_IO_QUEUES + 1]; /* IDT vector per MSI-X entry */
};

/* Admin opcodes (NVMe base spec; note Create IO SQ is 0x01). */
#define NVME_ADMIN_CREATE_IO_CQ 0x05
#define NVME_ADMIN_CREATE_IO_SQ 0x01
#define NVME_ADMIN_IDENTIFY     0x06

/* NVM opcodes. */
#define NVME_CMD_WRITE 0x01
#define NVME_CMD_READ  0x02

static struct nvme_ctrl ctrls[NVME_MAX_CTRLS];
static u32 ctrl_count;

static u32 nvme_read32(struct nvme_ctrl *c, u32 off) {
    return *(volatile u32 *)(c->mmio + off);
}

static void nvme_write32(struct nvme_ctrl *c, u32 off, u32 val) {
    *(volatile u32 *)(c->mmio + off) = val;
}

static u32 nvme_sq_db(struct nvme_ctrl *c, u32 qid) {
    return NVME_REG_DB_BASE + (qid * 2) * (4u << c->dstrd);
}

static u32 nvme_cq_db(struct nvme_ctrl *c, u32 qid) {
    return NVME_REG_DB_BASE + (qid * 2 + 1) * (4u << c->dstrd);
}

/* Create I/O queue command dwords (pure packing, host-testable).
 * CQ: CDW10 = QID<<16 | (qsize-1); CDW11 = IV<<16 | IEN<<1 | PC.
 * SQ: CDW10 as CQ; CDW11 = CQID<<16 | PC (physically contiguous). */
static u32 nvme_create_q_cdw10(u32 qid, u32 qsize) {
    return (qid << 16) | (qsize - 1);
}

static u32 nvme_create_cq_cdw11(u32 iv, bool irqs) {
    return (iv << 16) | (irqs ? 3u : 1u); /* PC | IEN */
}

static u32 nvme_create_sq_cdw11(u32 cqid) {
    return (cqid << 16) | 1u; /* PC */
}

/* One CQ scan: 1 = our CID completed (status ok), -1 = error status,
 * 0 = nothing new, 2 = consumed another CID's entry (keep looking). */
static int nvme_poll_once(struct nvme_ctrl *c, struct nvme_queue *q, u16 cid,
                          u32 qid, u32 *dw0_out, u32 *dw1_out) {
    volatile u32 *entry = &q->cq[q->cq_head * 4];
    u32 dw3 = entry[3];
    u32 phase = (dw3 >> 16) & 1u;
    if (phase != q->cq_phase) {
        return 0;
    }
    u16 entry_cid = (u16)(dw3 & 0xffffu);
    u32 status = (dw3 >> 17) & 0x7ffu;
    if (dw0_out != 0) {
        *dw0_out = entry[0];
    }
    if (dw1_out != 0) {
        *dw1_out = entry[1];
    }
    q->cq_head = (q->cq_head + 1) % q->qsize;
    if (q->cq_head == 0) {
        q->cq_phase ^= 1;
    }
    go_compiler_barrier();
    nvme_write32(c, nvme_cq_db(c, qid), q->cq_head);
    if (entry_cid != cid) {
        return 2;
    }
    return status == 0 ? 1 : -1;
}

/*
 * Submit one command and poll for completion.  Returns 0 on success.
 * sqe is the raw 64-byte command (16 dwords); the CID field is filled in.
 */
static int nvme_submit(struct nvme_ctrl *c, struct nvme_queue *q,
                       u32 sqe[16], u32 *dw0_out, u32 *dw1_out) {
    u16 cid = q->cid_next++;
    if (q->cid_next == 0) {
        q->cid_next = 1;
    }
    sqe[0] = (sqe[0] & 0xffffu) | ((u32)cid << 16);

    u32 tail = q->sq_tail;
    for (int i = 0; i < 16; i++) {
        q->sq[tail * 16 + i] = sqe[i];
    }
    go_compiler_barrier();
    q->sq_tail = (tail + 1) % q->qsize;

    u32 qid = q->qid;
    nvme_write32(c, nvme_sq_db(c, qid), q->sq_tail);

    if (c->irqs_on && sched_ready()) {
        for (u32 iter = 0; iter < 500; iter++) {
            int r = nvme_poll_once(c, q, cid, qid, dw0_out, dw1_out);
            if (r == 1) {
                return 0;
            }
            if (r == -1) {
                return -1;
            }
            (void)sem_down_timeout(&q->cq_sem, 2);
        }
        return -1;
    }
    for (u32 spun = 0; spun < NVME_POLL_LIMIT; spun++) {
        int r = nvme_poll_once(c, q, cid, qid, dw0_out, dw1_out);
        if (r == 1) {
            return 0;
        }
        if (r == -1) {
            return -1;
        }
    }
    return -1;
}

static int nvme_admin_cmd(struct nvme_ctrl *c, u8 opcode, u32 nsid,
                          u64 prp1, u64 prp2, u32 cdw10, u32 cdw11,
                          u32 *dw0_out, u32 *dw1_out) {
    u32 sqe[16];
    memset(sqe, 0, sizeof(sqe));
    sqe[0] = opcode;
    sqe[1] = nsid;
    sqe[6] = (u32)(prp1 & 0xffffffffULL);
    sqe[7] = (u32)(prp1 >> 32);
    sqe[8] = (u32)(prp2 & 0xffffffffULL);
    sqe[9] = (u32)(prp2 >> 32);
    sqe[10] = cdw10;
    sqe[11] = cdw11;
    return nvme_submit(c, &c->admin_q, sqe, dw0_out, dw1_out);
}

static int nvme_wait_rdy(struct nvme_ctrl *c, u32 want) {
    for (u32 spun = 0; spun < NVME_POLL_LIMIT; spun++) {
        if (((nvme_read32(c, NVME_REG_CSTS) & NVME_CSTS_RDY) != 0) == (want != 0)) {
            return 0;
        }
        go_cpu_relax();
    }
    return -1;
}

/* Per-queue ISR: arg is the queue whose CQ raised the interrupt.
 * In the shared-vector fallback (single MSI vector) arg is IO queue
 * 1, which is also where admin completions land — a spurious wakeup
 * the waiter simply re-polls through. */
static void nvme_irq_handler(u32 irq, struct interrupt_frame *frame,
                             void *arg) {
    (void)irq;
    (void)frame;
    struct nvme_queue *q = (struct nvme_queue *)arg;
    if (sched_ready()) {
        sem_up(&q->cq_sem);
    }
}

/* Allocate (but keep masked) interrupt vectors early in probing:
 * entry 0 for the admin CQ plus one per IO queue when MSI-X has
 * room.  Entries are unmasked at the end of probing once the queues
 * exist and handlers are installed. */
static void nvme_irq_setup(struct nvme_ctrl *c) {
    if (pci_msix_enable(c->dev, NVME_MAX_IO_QUEUES + 1, c->vectors,
                        &c->nvec) == 0 &&
        c->nvec > 0) {
        c->msix = true;
        return;
    }
    c->msix = false;
    c->nvec = 0;
    u32 v = pci_msi_enable(c->dev);
    if (v != 0) {
        c->vectors[0] = v;
        c->nvec = 1;
    } else {
        printf("nvme: no MSI-X/MSI available, staying polled\n");
    }
}

static int nvme_ctrl_init(struct nvme_ctrl *c) {
    u64 cap = (u64)nvme_read32(c, NVME_REG_CAP_LO) |
              ((u64)nvme_read32(c, NVME_REG_CAP_HI) << 32);
    c->dstrd = (u32)((cap >> 32) & 0xfu);
    sem_init(&c->admin_q.cq_sem, 0);
    nvme_irq_setup(c);

    u32 max_admin = (u32)(cap & 0xffffu) + 1;
    u32 admin_size = max_admin < NVME_ADMIN_QSIZE ? max_admin : NVME_ADMIN_QSIZE;
    if (admin_size < 2) {
        return -1;
    }

    /* Allocate admin queues (physically contiguous, zeroed). */
    u32 sq_pages = (admin_size * 64 + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
    u32 cq_pages = (admin_size * 16 + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
    uintptr_t asq_phys = pmm_alloc_contig(sq_pages, 1);
    uintptr_t acq_phys = pmm_alloc_contig(cq_pages, 1);
    if (asq_phys == 0 || acq_phys == 0) {
        return -1;
    }
    memset((void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)asq_phys), 0,
           (size_t)sq_pages * NVME_PAGE_SIZE);
    memset((void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)acq_phys), 0,
           (size_t)cq_pages * NVME_PAGE_SIZE);

    c->admin_q.sq = (volatile u32 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)asq_phys);
    c->admin_q.cq = (volatile u32 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)acq_phys);
    c->admin_q.qsize = admin_size;
    c->admin_q.sq_tail = 0;
    c->admin_q.cq_head = 0;
    c->admin_q.cq_phase = 1;
    c->admin_q.cid_next = 1;
    c->admin_q.qid = 0;

    /* Reset the controller and bring the admin queues up. */
    if ((nvme_read32(c, NVME_REG_CSTS) & NVME_CSTS_RDY) != 0) {
        nvme_write32(c, NVME_REG_CC, 0);
        if (nvme_wait_rdy(c, 0) < 0) {
            return -1;
        }
    }
    nvme_write32(c, NVME_REG_AQA, (admin_size - 1) | ((admin_size - 1) << 16));
    nvme_write32(c, NVME_REG_ASQ_LO, (u32)(asq_phys & 0xffffffffULL));
    nvme_write32(c, NVME_REG_ASQ_HI, (u32)(asq_phys >> 32));
    nvme_write32(c, NVME_REG_ACQ_LO, (u32)(acq_phys & 0xffffffffULL));
    nvme_write32(c, NVME_REG_ACQ_HI, (u32)(acq_phys >> 32));

    u32 cc = NVME_CC_EN | NVME_CC_CSS | NVME_CC_IOSQES(6) | NVME_CC_IOCQES(4);
    nvme_write32(c, NVME_REG_CC, cc);
    if (nvme_wait_rdy(c, 1) < 0) {
        return -1;
    }
    return 0;
}

/* Pick the IO queue for this submitter: spread by the CPU the
 * calling thread last ran on (queue i serves CPU i mod io_count);
 * queue 0 before the scheduler is up. */
static struct nvme_queue *nvme_pick_io_queue(struct nvme_ctrl *c) {
    u32 idx = 0;
    if (sched_ready() && c->io_count > 0) {
        struct thread *t = thread_current();
        if (t != 0) {
            idx = t->cpu % c->io_count;
        }
    }
    return &c->io_qs[idx];
}

static int nvme_xfer(struct nvme_ctrl *c, u64 lba, u32 count, void *buf, int write) {
    if (!c->used || c->io_count == 0) {
        return -1;
    }
    u32 sector_size = c->block_size;
    u32 max_sectors = (NVME_BOUNCE_PAGES * NVME_PAGE_SIZE) / sector_size;
    if (max_sectors == 0) {
        max_sectors = 1;
    }
    struct nvme_queue *q = nvme_pick_io_queue(c);
    /* Serialize on this queue's bounce buffer.  Pre-scheduler the
     * boot path is single-threaded, so the lock is skipped (sem_down
     * would spin there). */
    bool locked = sched_ready();
    if (locked) {
        sem_down(&q->xfer_sem);
    }
    u8 *user = (u8 *)buf;
    u32 done = 0;
    int rc = 0;
    while (done < count) {
        u32 chunk = count - done;
        if (chunk > max_sectors) {
            chunk = max_sectors;
        }
        u32 bytes = chunk * sector_size;
        if (write) {
            memcpy(q->bounce_virt, user, bytes);
        }
        go_compiler_barrier();

        u32 sqe[16];
        memset(sqe, 0, sizeof(sqe));
        sqe[0] = write ? NVME_CMD_WRITE : NVME_CMD_READ;
        sqe[1] = c->nsid;
        sqe[6] = (u32)(q->bounce_phys & 0xffffffffULL);
        sqe[7] = (u32)(q->bounce_phys >> 32);
        u64 prp2 = 0;
        if (bytes > NVME_PAGE_SIZE) {
            prp2 = q->bounce_phys + NVME_PAGE_SIZE;
        }
        sqe[8] = (u32)(prp2 & 0xffffffffULL);
        sqe[9] = (u32)(prp2 >> 32);
        u64 cur_lba = lba + done;
        sqe[10] = (u32)(cur_lba & 0xffffffffULL);
        sqe[11] = (u32)(cur_lba >> 32);
        sqe[12] = (chunk - 1) & 0xffffu;

        if (nvme_submit(c, q, sqe, 0, 0) < 0) {
            printf("nvme: %s failed at LBA %llu\n", write ? "write" : "read",
                   (unsigned long long)cur_lba);
            rc = -1;
            break;
        }
        if (!write) {
            memcpy(user, q->bounce_virt, bytes);
        }
        user += bytes;
        done += chunk;
    }
    if (locked) {
        sem_up(&q->xfer_sem);
    }
    return rc;
}

static int nvme_disk_read(void *priv, u64 lba, u32 count, void *buf) {
    return nvme_xfer((struct nvme_ctrl *)priv, lba, count, buf, 0);
}

static int nvme_disk_write(void *priv, u64 lba, u32 count, const void *buf) {
    return nvme_xfer((struct nvme_ctrl *)priv, lba, count, (void *)buf, 1);
}

static int nvme_probe(struct pci_device *dev) {
    if (ctrl_count >= NVME_MAX_CTRLS) {
        return -1;
    }
    struct nvme_ctrl *c = &ctrls[ctrl_count];
    memset(c, 0, sizeof(*c));
    c->dev = dev;
    c->nsid = 1;

    pci_enable_memory(dev);
    pci_enable_bus_master(dev);
    pci_disable_interrupts(dev);

    u32 bar0_lo = pci_config_read32(dev->bus, dev->slot, dev->func, 0x10);
    u64 bar0 = (u64)(bar0_lo & ~0xfull);
    if ((bar0_lo & 6u) == 4u) { /* 64-bit BAR */
        u32 bar0_hi = pci_config_read32(dev->bus, dev->slot, dev->func, 0x14);
        bar0 |= (u64)(bar0_hi & ~0xfull) << 32;
    }
    if (bar0 == 0) {
        return -1;
    }

    uintptr_t mmio = vmm_map_mmio((phys_addr_t)bar0, 0x4000);
    if (mmio == 0) {
        return -1;
    }
    c->mmio = (volatile u8 *)mmio;

    if (nvme_ctrl_init(c) < 0) {
        printf("nvme: controller init failed\n");
        return -1;
    }

    /* Scratch page for Identify data. */
    uintptr_t ident_phys = pmm_alloc_zeroed();
    if (ident_phys == 0) {
        return -1;
    }
    void *ident = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)ident_phys);

    /* Identify Controller: number of namespaces at offset 516. */
    if (nvme_admin_cmd(c, NVME_ADMIN_IDENTIFY, 0, ident_phys, 0, 0, 0, 0, 0) < 0) {
        printf("nvme: identify controller failed\n");
        return -1;
    }
    u32 nnamespaces = *(volatile u32 *)((u8 *)ident + 516);
    if (nnamespaces == 0) {
        printf("nvme: no namespaces reported\n");
        return -1;
    }

    /* Identify Namespace 1. */
    memset(ident, 0, NVME_PAGE_SIZE);
    if (nvme_admin_cmd(c, NVME_ADMIN_IDENTIFY, 1, ident_phys, 0, 1, 0, 0, 0) < 0) {
        printf("nvme: identify namespace failed\n");
        return -1;
    }
    c->ns_size = *(volatile u64 *)ident;                       /* NSZE */
    u8 flbas = *((volatile u8 *)ident + 26);                   /* FLBAS */
    u32 lbaformat = *(volatile u32 *)((u8 *)ident + 128 + (size_t)flbas * 16);
    u32 lbads = (lbaformat >> 16) & 0xffu;
    c->block_size = 1u << lbads;
    if (c->ns_size == 0 || c->block_size == 0) {
        printf("nvme: namespace is empty\n");
        return -1;
    }

    /* I/O queues: create pairs until the device or the vector budget
     * says stop (at least one pair is required).  With dedicated
     * MSI-X vectors (entry 0 = admin) IO queue i takes entry i; with
     * a single shared vector (MSI, or a 1-entry table) only queue 1
     * is created, with IV 0.  Queue size is capped by CAP.MQES. */
    u64 cap = (u64)nvme_read32(c, NVME_REG_CAP_LO) |
              ((u64)nvme_read32(c, NVME_REG_CAP_HI) << 32);
    u32 io_size = NVME_IO_QSIZE;
    u32 mqes = (u32)(cap & 0xffffu) + 1;
    if (io_size > mqes) {
        io_size = mqes;
    }
    if (io_size < 2) {
        return -1;
    }
    bool dedicated = c->msix && c->nvec > 1;
    u32 want_queues = NVME_MAX_IO_QUEUES;
    if (dedicated && want_queues > c->nvec - 1) {
        want_queues = c->nvec - 1;
    }
    if (!dedicated) {
        want_queues = 1;
    }
    for (u32 qid = 1; qid <= want_queues; qid++) {
        struct nvme_queue *q = &c->io_qs[qid - 1];
        u32 sq_pages = (io_size * 64 + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
        u32 cq_pages = (io_size * 16 + NVME_PAGE_SIZE - 1) / NVME_PAGE_SIZE;
        uintptr_t iosq_phys = pmm_alloc_contig(sq_pages, 1);
        uintptr_t iocq_phys = pmm_alloc_contig(cq_pages, 1);
        q->bounce_phys =
            (iosq_phys != 0 && iocq_phys != 0)
                ? pmm_alloc_contig(NVME_BOUNCE_PAGES, 1)
                : 0;
        if (iosq_phys == 0 || iocq_phys == 0 || q->bounce_phys == 0) {
            printf("nvme: IO queue %u allocation failed\n", qid);
            break;
        }
        memset((void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)iosq_phys), 0,
               (size_t)sq_pages * NVME_PAGE_SIZE);
        memset((void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)iocq_phys), 0,
               (size_t)cq_pages * NVME_PAGE_SIZE);

        q->sq = (volatile u32 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)iosq_phys);
        q->cq = (volatile u32 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)iocq_phys);
        q->qsize = io_size;
        q->sq_tail = 0;
        q->cq_head = 0;
        q->cq_phase = 1;
        q->cid_next = 1;
        q->qid = qid;
        q->bounce_virt = (void *)(uintptr_t)
            vmm_phys_to_virt((phys_addr_t)q->bounce_phys);
        sem_init(&q->cq_sem, 0);
        sem_init(&q->xfer_sem, 1);

        u32 iv = dedicated ? qid : 0;
        if (nvme_admin_cmd(c, NVME_ADMIN_CREATE_IO_CQ, 0, iocq_phys, 0,
                           nvme_create_q_cdw10(qid, io_size),
                           nvme_create_cq_cdw11(iv, c->nvec > 0),
                           0, 0) < 0) {
            printf("nvme: create IO completion queue %u failed\n", qid);
            break;
        }
        if (nvme_admin_cmd(c, NVME_ADMIN_CREATE_IO_SQ, 0, iosq_phys, 0,
                           nvme_create_q_cdw10(qid, io_size),
                           nvme_create_sq_cdw11(qid), 0, 0) < 0) {
            printf("nvme: create IO submission queue %u failed\n", qid);
            break;
        }
        c->io_count = qid;
    }
    if (c->io_count == 0) {
        return -1;
    }

    /* Install per-queue handlers and unmask what was installed. */
    if (c->nvec > 0) {
        bool ok = false;
        if (dedicated) {
            if (irq_install(c->vectors[0] - IRQ_BASE, nvme_irq_handler,
                            &c->admin_q) == 0) {
                if (c->dev->msix_table != 0) {
                    pci_msix_unmask(c->dev, 0);
                }
            }
            for (u32 i = 1; i <= c->io_count; i++) {
                if (irq_install(c->vectors[i] - IRQ_BASE, nvme_irq_handler,
                                &c->io_qs[i - 1]) == 0) {
                    ok = true;
                    if (c->dev->msix_table != 0) {
                        pci_msix_unmask(c->dev, i);
                    }
                }
            }
        } else {
            ok = irq_install(c->vectors[0] - IRQ_BASE, nvme_irq_handler,
                             &c->io_qs[0]) == 0;
            if (ok && c->dev->msix_table != 0) {
                pci_msix_unmask(c->dev, 0); /* 1-entry table, shared */
            }
        }
        if (ok) {
            c->irqs_on = true;
            printf("nvme: interrupts enabled (%u IO queue%s)\n",
                   c->io_count, c->io_count == 1 ? "" : "s");
        }
    }
    c->used = true;
    ctrl_count++;

    char name[16];
    snprintf(name, sizeof(name), "nvme%u", (unsigned)(ctrl_count - 1));
    disk_add(name, c->ns_size, c->block_size, c, nvme_disk_read, nvme_disk_write);

    printf("nvme: %u namespace(s), %llu blocks x %u bytes\n",
           (unsigned)nnamespaces, (unsigned long long)c->ns_size,
           (unsigned)c->block_size);
    return 0;
}

static struct pci_driver nvme_driver = {
    .name = "nvme",
    .class_mask = 0xffffffu,
    .class_value = (0x01u << 16) | (0x08u << 8) | 0x02u,
    .probe = nvme_probe,
};

void nvme_driver_init(void) {
    pci_register_driver(&nvme_driver);
}
