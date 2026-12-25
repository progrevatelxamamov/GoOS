/*
 * AHCI 1.x SATA block driver.
 *
 * DMA commands complete polled during probing; once the scheduler
 * is up the controller is switched to MSI-X/MSI interrupts (per-port
 * PxIS is drained by the ISR into a shadow + semaphore post, and
 * ahci_exec blocks on it with a timed re-poll fallback).
 *   - BAR5 (ABAR) MMIO HBA bring-up and reset
 *   - per-port command list / FIS receive area / command table allocation
 *   - IDENTIFY DEVICE for capacity and sector size
 *   - READ DMA EXT / WRITE DMA EXT through an 8 KiB bounce buffer
 *   - NCQ (FPDMA READ/WRITE, tags 1..16 with per-tag bounce buffers)
 *     when the HBA and device report support, with READ LOG EXT
 *     based error recovery and fallback to the legacy path
 *
 * Each attached SATA disk is registered with the block layer in disk.c
 * as "ahci0", "ahci1", ... in probe order.
 */

#include <drivers/ahci.h>
#include <disk.h>
#include <pci.h>
#include <compiler.h>
#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>
#include <sched.h>
#include <sync/spinlock.h>
#include <arch/x86/interrupt.h>

#include <mm/pmm.h>
#include <mm/vmm.h>

/* HBA registers. */
#define AHCI_REG_CAP       0x00
#define AHCI_REG_GHC       0x04
#define AHCI_REG_IS        0x08
#define AHCI_REG_PI        0x0c
#define AHCI_REG_VS        0x10

#define AHCI_GHC_HR (1u << 0)
#define AHCI_GHC_IE (1u << 1)
#define AHCI_GHC_AE (1u << 31)

/* Port register offsets (added to 0x100 + index * 0x80). */
#define AHCI_PX_CLB   0x00
#define AHCI_PX_CLBU  0x04
#define AHCI_PX_FB    0x08
#define AHCI_PX_FBU   0x0c
#define AHCI_PX_IS    0x10
#define AHCI_PX_IE    0x14
#define AHCI_PX_CMD   0x18
#define AHCI_PX_TFD   0x20
#define AHCI_PX_SIG   0x24
#define AHCI_PX_SSTS  0x28
#define AHCI_PX_SCTL  0x2c
#define AHCI_PX_SERR  0x30
#define AHCI_PX_SACT  0x38
#define AHCI_PX_CI    0x40

#define AHCI_CMD_ST  (1u << 0)   /* start */
#define AHCI_CMD_FRE (1u << 4)   /* FIS receive enable */
#define AHCI_CMD_FR  (1u << 14)  /* FIS receive running */
#define AHCI_CMD_CR  (1u << 15)  /* command list running */

#define AHCI_PX_TFD_BSY (1u << 7)
#define AHCI_PX_TFD_DRQ (1u << 3)

#define AHCI_IS_TFES (1u << 30)  /* task file error */
#define AHCI_PXIE_DHRS (1u << 0) /* DMA setup FIS done */

/* NCQ (native command queueing) constants. */
#define AHCI_CAP_NQS          (1u << 31) /* CAP: NCQ support */
#define ATA_CMD_READ_LOG_EXT  0x2f
#define ATA_CMD_FPDMA_READ    0x60
#define ATA_CMD_FPDMA_WRITE   0x61
#define ATA_NCQ_ERROR_LOG     0x0fu  /* READ LOG EXT page: NCQ error/sense */
#define AHCI_NCQ_MAX_TAGS     16u    /* NCQ tags 1..16; slot 0 stays legacy */
#define AHCI_NCQ_TABLE_STRIDE 256u   /* per-slot command table stride */

#define AHCI_MAX_CTRLS 4
#define AHCI_MAX_PORTS_PER_CTRL 32
#define AHCI_MAX_PORTS 64
#define AHCI_POLL_LIMIT 20000000u
#define AHCI_BOUNCE_PAGES 2

struct ahci_prdt_entry {
    u32 dba;
    u32 dbau;
    u32 reserved;
    u32 dbc; /* byte count - 1 in bits 21:0 */
} GOPACKED;

struct ahci_cmd_header {
    u32 flags;   /* CFL[4:0], W[6], P[7], PRDTL[31:16] */
    u32 prdbc;   /* bytes actually transferred */
    u32 ctba;
    u32 ctbau;
    u32 reserved[4];
} GOPACKED;

struct ahci_cmd_table {
    u8 cfis[64];
    u8 acmd[16];
    u8 reserved[48];
    struct ahci_prdt_entry prdt[1];
} GOPACKED;

struct ahci_port {
    struct pci_device *dev;
    volatile u8 *abar;
    u32 port_index;
    u32 reg_base;

    struct ahci_cmd_header *cmd_headers;
    uintptr_t cmd_headers_phys;
    struct ahci_cmd_table *cmd_table;
    uintptr_t cmd_table_phys;
    void *fis_virt;
    uintptr_t fis_phys;
    void *bounce_virt;
    uintptr_t bounce_phys;

    u64 sector_count;
    u32 sector_size;
    bool used;

    struct semaphore done_sem; /* posted by the ISR on PxIS events */
    volatile u32 is_shadow;    /* PxIS bits seen (and cleared) by ISR */
    bool irqs_on;

    /* NCQ state.  Tags 1..ncq_depth map to command slots 1..ncq_depth;
     * slot 0 remains reserved for legacy non-NCQ commands (IDENTIFY,
     * READ LOG EXT error recovery).  Each tag owns a bounce buffer and
     * a 256-byte command table so several FPDMA commands can be in
     * flight at once. */
    u32 ncq_depth;                    /* 0 = NCQ disabled on this port */
    bool ncq_broken;                  /* recovery failed: stay legacy */
    u32 ncq_inflight;                 /* bitmask of allocated tags */
    spinlock_t ncq_lock;              /* guards ncq_inflight */
    struct ahci_cmd_table *ncq_tables; /* one table per tag */
    uintptr_t ncq_tables_phys;
    void *ncq_bounce_virt;            /* per-tag bounce buffers */
    uintptr_t ncq_bounce_phys;
};

static struct ahci_port ahci_ports[AHCI_MAX_PORTS];
static u32 ahci_port_count;
static u32 ahci_ctrl_count;

static u32 ahci_hba_read32(struct ahci_port *p, u32 off) {
    return *(volatile u32 *)(p->abar + off);
}

static void ahci_hba_write32(struct ahci_port *p, u32 off, u32 val) {
    *(volatile u32 *)(p->abar + off) = val;
}

static u32 ahci_px_read32(struct ahci_port *p, u32 off) {
    return ahci_hba_read32(p, p->reg_base + off);
}

static void ahci_px_write32(struct ahci_port *p, u32 off, u32 val) {
    ahci_hba_write32(p, p->reg_base + off, val);
}

static int ahci_wait_tfd_clear(struct ahci_port *p) {
    for (u32 spun = 0; spun < AHCI_POLL_LIMIT; spun++) {
        if ((ahci_px_read32(p, AHCI_PX_TFD) &
             (AHCI_PX_TFD_BSY | AHCI_PX_TFD_DRQ)) == 0) {
            return 0;
        }
        go_cpu_relax();
    }
    return -1;
}

static void ahci_port_stop(struct ahci_port *p) {
    u32 cmd = ahci_px_read32(p, AHCI_PX_CMD);
    cmd &= ~(AHCI_CMD_ST | AHCI_CMD_FRE);
    ahci_px_write32(p, AHCI_PX_CMD, cmd);
    for (u32 spun = 0; spun < AHCI_POLL_LIMIT; spun++) {
        if ((ahci_px_read32(p, AHCI_PX_CMD) & AHCI_CMD_CR) == 0) {
            break;
        }
        go_cpu_relax();
    }
}

/* Completion probe for the slot-0 command.  Returns 1 = done OK,
 * 0 = still running, -1 = error.  TFES is consulted from the ISR
 * shadow too (the ISR write-clears PxIS). */
static int ahci_poll_done(struct ahci_port *p, u8 ata_cmd, u32 bytes) {
    u32 is = ahci_px_read32(p, AHCI_PX_IS) | p->is_shadow;
    p->is_shadow = 0;
    if ((is & AHCI_IS_TFES) != 0) {
        printf("ahci: port %u command 0x%02x task-file error (IS=0x%x)\n",
               p->port_index, ata_cmd, is);
        return -1;
    }
    if ((ahci_px_read32(p, AHCI_PX_CI) & 1u) == 0) {
        struct ahci_cmd_header *hdr = &p->cmd_headers[0];
        u32 transferred = *(volatile u32 *)&hdr->prdbc;
        if (transferred != bytes) {
            printf("ahci: port %u short transfer %u of %u bytes\n",
                   p->port_index, transferred, bytes);
            return -1;
        }
        ahci_px_write32(p, AHCI_PX_IS, 0xffffffffu);
        return 1;
    }
    return 0;
}

/* Issue one legacy (non-NCQ) ATA DMA command on slot 0 and poll for
 * completion.  `features` lands in the FIS Features field (used by
 * READ LOG EXT to select the log page). */
static int ahci_exec(struct ahci_port *p, u8 ata_cmd, u16 features, u64 lba,
                     u32 sectors, u32 bytes, bool is_write) {
    if (ahci_wait_tfd_clear(p) < 0) {
        return -1;
    }
    if ((ahci_px_read32(p, AHCI_PX_CI) & 1u) != 0) {
        return -1;
    }

    struct ahci_cmd_header *hdr = &p->cmd_headers[0];
    struct ahci_cmd_table *table = p->cmd_table;
    memset(hdr, 0, sizeof(*hdr));
    memset(table, 0, sizeof(*table));

    /* Register FIS: host-to-device. */
    u8 *fis = table->cfis;
    fis[0] = 0x27;              /* FIS type: Register */
    fis[1] = 0x80;              /* C bit: command */
    fis[2] = ata_cmd;
    fis[3] = (u8)(features & 0xffu); /* features low */
    if (ata_cmd != 0xec) {      /* IDENTIFY has no LBA/count fields */
        fis[4] = (u8)(lba & 0xffu);
        fis[5] = (u8)((lba >> 8) & 0xffu);
        fis[6] = (u8)((lba >> 16) & 0xffu);
        fis[7] = (u8)(0x40u | ((lba >> 24) & 0x0fu));
        fis[8] = (u8)((lba >> 24) & 0xffu);
        fis[9] = (u8)((lba >> 32) & 0xffu);
        fis[10] = (u8)((lba >> 40) & 0xffu);
        fis[11] = (u8)((features >> 8) & 0xffu); /* features high */
        fis[12] = (u8)(sectors & 0xffu);
        fis[13] = (u8)((sectors >> 8) & 0xffu);
    } else {
        fis[7] = 0x40;
    }

    table->prdt[0].dba = (u32)(p->bounce_phys & 0xffffffffu);
    table->prdt[0].dbau = (u32)((u64)p->bounce_phys >> 32);
    table->prdt[0].reserved = 0;
    table->prdt[0].dbc = (bytes - 1) & 0x3fffffu;

    hdr->flags = 5u | (is_write ? (1u << 6) : 0u) | (1u << 7) |
                 (1u << 16);    /* PRDTL = 1 */
    hdr->ctba = (u32)(p->cmd_table_phys & 0xffffffffu);
    hdr->ctbau = (u32)((u64)p->cmd_table_phys >> 32);

    ahci_px_write32(p, AHCI_PX_IS, 0xffffffffu);
    ahci_px_write32(p, AHCI_PX_SERR, 0xffffffffu);
    go_compiler_barrier();
    fence();

    ahci_px_write32(p, AHCI_PX_CI, 1u);

    if (p->irqs_on && sched_ready()) {
        for (u32 iter = 0; iter < 500; iter++) {
            int r = ahci_poll_done(p, ata_cmd, bytes);
            if (r != 0) {
                return r > 0 ? 0 : -1;
            }
            (void)sem_down_timeout(&p->done_sem, 2);
        }
    } else {
        for (u32 spun = 0; spun < AHCI_POLL_LIMIT; spun++) {
            int r = ahci_poll_done(p, ata_cmd, bytes);
            if (r != 0) {
                return r > 0 ? 0 : -1;
            }
            go_cpu_relax();
        }
    }
    printf("ahci: port %u command 0x%02x timed out\n",
           p->port_index, ata_cmd);
    return -1;
}

/* ---- NCQ (FPDMA) support -------------------------------------------
 * Tags 1..ncq_depth map to command slots 1..ncq_depth.  Issue order
 * follows libahci's ahci_qc_issue(): set the slot bit in PxSACT,
 * then in PxCI.  The HBA clears both bits as commands complete and
 * raises DHRS; TFES marks a port-wide error.  In the NCQ FIS the
 * sector count moves to the Features field and the Sector Count
 * field carries tag << 3 (libata ata_build_rw_tf). */

static void *ahci_ncq_bounce_virt(struct ahci_port *p, u32 tag) {
    return (u8 *)p->ncq_bounce_virt +
           (tag - 1) * (AHCI_BOUNCE_PAGES * PAGE_SIZE_4K);
}

static uintptr_t ahci_ncq_bounce_phys(struct ahci_port *p, u32 tag) {
    return p->ncq_bounce_phys +
           (tag - 1) * (AHCI_BOUNCE_PAGES * PAGE_SIZE_4K);
}

static struct ahci_cmd_table *ahci_ncq_table(struct ahci_port *p, u32 tag) {
    return (struct ahci_cmd_table *)((u8 *)p->ncq_tables +
                                     (tag - 1) * AHCI_NCQ_TABLE_STRIDE);
}

static uintptr_t ahci_ncq_table_phys(struct ahci_port *p, u32 tag) {
    return p->ncq_tables_phys + (tag - 1) * AHCI_NCQ_TABLE_STRIDE;
}

/* Claim a free NCQ tag (1..ncq_depth).  0 = none free. */
static u32 ahci_ncq_alloc_tag(struct ahci_port *p) {
    u32 flags = spinlock_lock(&p->ncq_lock);
    u32 tag = 0;
    for (u32 t = 1; t <= p->ncq_depth; t++) {
        if ((p->ncq_inflight & (1u << t)) == 0) {
            p->ncq_inflight |= (1u << t);
            tag = t;
            break;
        }
    }
    spinlock_unlock(&p->ncq_lock, flags);
    return tag;
}

static void ahci_ncq_release_tag(struct ahci_port *p, u32 tag) {
    u32 flags = spinlock_lock(&p->ncq_lock);
    p->ncq_inflight &= ~(1u << tag);
    spinlock_unlock(&p->ncq_lock, flags);
}

/* Issue one FPDMA READ/WRITE for a previously allocated tag.  For
 * writes the tag's bounce buffer must already hold the data. */
static int ahci_ncq_issue(struct ahci_port *p, u32 tag, bool is_write,
                          u64 lba, u32 sectors) {
    u32 bytes = sectors * p->sector_size;
    if ((ahci_px_read32(p, AHCI_PX_CI) & (1u << tag)) != 0) {
        return -1; /* slot still busy: queue wedged */
    }
    struct ahci_cmd_header *hdr = &p->cmd_headers[tag];
    struct ahci_cmd_table *table = ahci_ncq_table(p, tag);
    memset(hdr, 0, sizeof(*hdr));
    memset(table, 0, AHCI_NCQ_TABLE_STRIDE);

    u8 *fis = table->cfis;
    fis[0] = 0x27;              /* FIS type: Register */
    fis[1] = 0x80;              /* C bit: command */
    fis[2] = is_write ? ATA_CMD_FPDMA_WRITE : ATA_CMD_FPDMA_READ;
    fis[3] = (u8)(sectors & 0xffu);          /* Features low */
    fis[4] = (u8)(lba & 0xffu);
    fis[5] = (u8)((lba >> 8) & 0xffu);
    fis[6] = (u8)((lba >> 16) & 0xffu);
    fis[7] = 0x40;                           /* Device: LBA */
    fis[8] = (u8)((lba >> 24) & 0xffu);
    fis[9] = (u8)((lba >> 32) & 0xffu);
    fis[10] = (u8)((lba >> 40) & 0xffu);
    fis[11] = (u8)((sectors >> 8) & 0xffu);  /* Features high */
    fis[12] = (u8)(tag << 3);                /* NCQ tag */
    fis[13] = 0;

    uintptr_t bounce = ahci_ncq_bounce_phys(p, tag);
    table->prdt[0].dba = (u32)(bounce & 0xffffffffu);
    table->prdt[0].dbau = (u32)((u64)bounce >> 32);
    table->prdt[0].reserved = 0;
    table->prdt[0].dbc = (bytes - 1) & 0x3fffffu;

    hdr->flags = 5u | (is_write ? (1u << 6) : 0u) | (1u << 7) |
                 (1u << 16);    /* PRDTL = 1 */
    uintptr_t tphys = ahci_ncq_table_phys(p, tag);
    hdr->ctba = (u32)(tphys & 0xffffffffu);
    hdr->ctbau = (u32)((u64)tphys >> 32);

    go_compiler_barrier();
    fence();
    ahci_px_write32(p, AHCI_PX_SACT, 1u << tag);
    ahci_px_write32(p, AHCI_PX_CI, 1u << tag);
    return 0;
}

/* Completion probe: 1 = done OK, 0 = running, -1 = error.  Unlike the
 * slot-0 probe this does not consume is_shadow: TFES is port-wide and
 * every outstanding waiter must observe it.  The shadow is cleared by
 * ahci_ncq_recover() and by the legacy slot-0 path. */
static int ahci_ncq_poll(struct ahci_port *p, u32 tag, u32 bytes) {
    u32 is = ahci_px_read32(p, AHCI_PX_IS) | p->is_shadow;
    if ((is & AHCI_IS_TFES) != 0) {
        return -1;
    }
    if ((ahci_px_read32(p, AHCI_PX_CI) & (1u << tag)) == 0) {
        struct ahci_cmd_header *hdr = &p->cmd_headers[tag];
        u32 transferred = *(volatile u32 *)&hdr->prdbc;
        return transferred == bytes ? 1 : -1;
    }
    return 0;
}

static int ahci_ncq_wait(struct ahci_port *p, u32 tag, u32 bytes) {
    if (p->irqs_on && sched_ready()) {
        for (u32 iter = 0; iter < 500; iter++) {
            int r = ahci_ncq_poll(p, tag, bytes);
            if (r != 0) {
                return r;
            }
            (void)sem_down_timeout(&p->done_sem, 2);
        }
    } else {
        for (u32 spun = 0; spun < AHCI_POLL_LIMIT; spun++) {
            int r = ahci_ncq_poll(p, tag, bytes);
            if (r != 0) {
                return r;
            }
            go_cpu_relax();
        }
    }
    return -1; /* timed out */
}

/* Recover the port after an NCQ error: let the queue drain, free all
 * tags, then READ LOG EXT page 0x0F (the NCQ error log) to release
 * the device-side error state.  If even that fails, bounce the port
 * and retire NCQ for good (the legacy path keeps working). */
static int ahci_ncq_recover(struct ahci_port *p) {
    printf("ahci: port %u NCQ error, recovering\n", p->port_index);
    u32 mask = 0;
    for (u32 t = 1; t <= p->ncq_depth; t++) {
        mask |= (1u << t);
    }
    for (u32 spun = 0; spun < AHCI_POLL_LIMIT; spun++) {
        if ((ahci_px_read32(p, AHCI_PX_CI) & mask) == 0 &&
            (ahci_px_read32(p, AHCI_PX_SACT) & mask) == 0) {
            break;
        }
        go_cpu_relax();
    }
    u32 flags = spinlock_lock(&p->ncq_lock);
    p->ncq_inflight = 0;
    spinlock_unlock(&p->ncq_lock, flags);
    ahci_px_write32(p, AHCI_PX_IS, 0xffffffffu);
    p->is_shadow = 0;
    ahci_px_write32(p, AHCI_PX_SERR, 0xffffffffu);
    fence();

    memset(p->bounce_virt, 0, 512);
    if (ahci_exec(p, ATA_CMD_READ_LOG_EXT, ATA_NCQ_ERROR_LOG, 0, 1, 512,
                  false) == 0) {
        return 0;
    }
    printf("ahci: port %u NCQ recovery via READ LOG failed, "
           "disabling NCQ\n", p->port_index);
    ahci_port_stop(p);
    (void)ahci_wait_tfd_clear(p);
    ahci_px_write32(p, AHCI_PX_SERR, 0xffffffffu);
    ahci_px_write32(p, AHCI_PX_IS, 0xffffffffu);
    p->is_shadow = 0;
    ahci_px_write32(p, AHCI_PX_CMD,
                    ahci_px_read32(p, AHCI_PX_CMD) | AHCI_CMD_FRE);
    ahci_px_write32(p, AHCI_PX_CMD,
                    ahci_px_read32(p, AHCI_PX_CMD) | AHCI_CMD_ST);
    (void)ahci_wait_tfd_clear(p);
    p->ncq_broken = true;
    return -1;
}

static int ahci_xfer(struct ahci_port *p, u64 lba, u32 count,
                     void *buf, int write_) {
    if (!p->used || p->sector_size == 0) {
        return -1;
    }
    if (lba > p->sector_count || count > p->sector_count - lba) {
        return -1;
    }
    u32 max_sectors = (AHCI_BOUNCE_PAGES * PAGE_SIZE_4K) / p->sector_size;
    if (max_sectors == 0) {
        return -1;
    }
    u8 *user = (u8 *)buf;
    u32 done = 0;

    /* Pipelined NCQ path: issue several FPDMA commands, each against
     * its own tag's bounce buffer, then collect them in order.  On
     * any NCQ error the port is recovered and the rest of the request
     * is completed by the legacy slot-0 path below. */
    if (p->ncq_depth > 0 && !p->ncq_broken) {
        while (done < count) {
            u32 tags[AHCI_NCQ_MAX_TAGS];
            u32 secs[AHCI_NCQ_MAX_TAGS];
            u32 lens[AHCI_NCQ_MAX_TAGS];
            u32 n = 0;
            u32 submitted = 0; /* sectors in this batch */
            while (n < p->ncq_depth && done + submitted < count) {
                u32 chunk = count - done - submitted;
                if (chunk > max_sectors) {
                    chunk = max_sectors;
                }
                u32 tag = ahci_ncq_alloc_tag(p);
                if (tag == 0) {
                    break;
                }
                u32 bytes = chunk * p->sector_size;
                if (write_) {
                    memcpy(ahci_ncq_bounce_virt(p, tag),
                           user + (done + submitted) * p->sector_size,
                           bytes);
                }
                go_compiler_barrier();
                fence();
                if (ahci_ncq_issue(p, tag, write_ != 0,
                                   lba + done + submitted, chunk) < 0) {
                    ahci_ncq_release_tag(p, tag);
                    break;
                }
                tags[n] = tag;
                secs[n] = chunk;
                lens[n] = bytes;
                n++;
                submitted += chunk;
            }
            if (n == 0) {
                break; /* nothing issued: fall through to legacy */
            }
            bool failed = false;
            for (u32 i = 0; i < n; i++) {
                int r = ahci_ncq_wait(p, tags[i], lens[i]);
                if (r < 0) {
                    printf("ahci: port %u NCQ tag %u failed\n",
                           p->port_index, tags[i]);
                    failed = true;
                    break;
                }
                if (!write_) {
                    memcpy(user + done * p->sector_size,
                           ahci_ncq_bounce_virt(p, tags[i]), lens[i]);
                }
                ahci_ncq_release_tag(p, tags[i]);
                done += secs[i];
            }
            if (failed) {
                (void)ahci_ncq_recover(p);
                break; /* legacy phase retries from `done` */
            }
        }
    }

    /* Legacy slot-0 path (READ/WRITE DMA EXT). */
    while (done < count) {
        u32 chunk = count - done;
        if (chunk > max_sectors) {
            chunk = max_sectors;
        }
        u32 bytes = chunk * p->sector_size;
        u8 ata_cmd = write_ ? 0x35 : 0x25; /* WRITE/READ DMA EXT */
        if (write_) {
            memcpy(p->bounce_virt, user + done * p->sector_size, bytes);
        }
        go_compiler_barrier();
        fence();
        if (ahci_exec(p, ata_cmd, 0, lba + done, chunk, bytes,
                      write_ != 0) < 0) {
            return -1;
        }
        if (!write_) {
            memcpy(user + done * p->sector_size, p->bounce_virt, bytes);
        }
        done += chunk;
    }
    return 0;
}

static int ahci_disk_read(void *priv, u64 lba, u32 count, void *buf) {
    return ahci_xfer((struct ahci_port *)priv, lba, count, buf, 0);
}

static int ahci_disk_write(void *priv, u64 lba, u32 count, const void *buf) {
    return ahci_xfer((struct ahci_port *)priv, lba, count, (void *)buf, 1);
}

static void *ahci_alloc_page(uintptr_t *phys_out) {
    uintptr_t phys = pmm_alloc_contig(1, 1);
    if (phys == 0) {
        return 0;
    }
    void *virt = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    memset(virt, 0, PAGE_SIZE_4K);
    *phys_out = phys;
    return virt;
}

static int ahci_port_init(struct ahci_port *p, struct pci_device *dev,
                          volatile u8 *abar, u32 port_index) {
    memset(p, 0, sizeof(*p));
    p->dev = dev;
    p->abar = abar;
    sem_init(&p->done_sem, 0);
    p->port_index = port_index;
    p->reg_base = 0x100u + port_index * 0x80u;

    u32 ssts = ahci_px_read32(p, AHCI_PX_SSTS);
    if ((ssts & 0xfu) != 3u) {          /* DET: device present */
        return -1;
    }
    u32 sig = ahci_px_read32(p, AHCI_PX_SIG);
    if (sig != 0x00000101u) {           /* SATA device, not ATAPI */
        return -1;
    }

    ahci_port_stop(p);
    if (ahci_wait_tfd_clear(p) < 0) {
        return -1;
    }
    ahci_px_write32(p, AHCI_PX_SERR, 0xffffffffu);
    ahci_px_write32(p, AHCI_PX_IS, 0xffffffffu);
    ahci_px_write32(p, AHCI_PX_IE, 0);

    p->cmd_headers = ahci_alloc_page(&p->cmd_headers_phys);
    p->cmd_table = ahci_alloc_page(&p->cmd_table_phys);
    p->fis_virt = ahci_alloc_page(&p->fis_phys);
    if (!p->cmd_headers || !p->cmd_table || !p->fis_virt) {
        return -1;
    }
    p->bounce_phys = pmm_alloc_contig(AHCI_BOUNCE_PAGES, 1);
    if (p->bounce_phys == 0) {
        return -1;
    }
    p->bounce_virt = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)p->bounce_phys);
    memset(p->bounce_virt, 0, AHCI_BOUNCE_PAGES * PAGE_SIZE_4K);

    ahci_px_write32(p, AHCI_PX_CLB, (u32)(p->cmd_headers_phys & 0xffffffffu));
    ahci_px_write32(p, AHCI_PX_CLBU, (u32)((u64)p->cmd_headers_phys >> 32));
    ahci_px_write32(p, AHCI_PX_FB, (u32)(p->fis_phys & 0xffffffffu));
    ahci_px_write32(p, AHCI_PX_FBU, (u32)((u64)p->fis_phys >> 32));

    /* Run the port: enable FIS reception, then command issuing. */
    ahci_px_write32(p, AHCI_PX_CMD,
                    ahci_px_read32(p, AHCI_PX_CMD) | AHCI_CMD_FRE);
    ahci_px_write32(p, AHCI_PX_CMD,
                    ahci_px_read32(p, AHCI_PX_CMD) | AHCI_CMD_ST);
    if (ahci_wait_tfd_clear(p) < 0) {
        return -1;
    }

    /* IDENTIFY DEVICE (0xEC), one 512-byte block in the bounce buffer. */
    memset(p->bounce_virt, 0, 512);
    go_compiler_barrier();
    fence();
    if (ahci_exec(p, 0xec, 0, 0, 0, 512, false) < 0) {
        printf("ahci: port %u IDENTIFY failed\n", port_index);
        return -1;
    }
    volatile u16 *id = (volatile u16 *)p->bounce_virt;
    if ((id[49] & (1u << 8)) == 0) {    /* DMA supported (word 49, bit 8) */
        printf("ahci: port %u does not report DMA support\n", port_index);
        return -1;
    }

    /* Logical sector size: only plain 512-byte devices for now.  Drives
     * reporting a larger logical sector (word 106 bit 14) are skipped. */
    p->sector_size = 512;
    if ((id[106] & 0x4000u) != 0) {
        printf("ahci: port %u has >512-byte logical sectors, unsupported\n",
               port_index);
        return -1;
    }

    if ((id[83] & (1u << 14)) != 0) {   /* LBA48 supported */
        p->sector_count = (u64)id[100] | ((u64)id[101] << 16) |
                          ((u64)id[102] << 32) | ((u64)id[103] << 48);
    } else {
        p->sector_count = (u64)id[60] | ((u64)id[61] << 16);
    }
    if (p->sector_count == 0) {
        printf("ahci: port %u reports zero capacity\n", port_index);
        return -1;
    }

    /* NCQ: enable when the HBA (CAP.NQS) and the device (IDENTIFY
     * word 76 bit 8) both support it.  Queue depth comes from word 75
     * bits 4:0 (stored value is depth - 1).  Per current ATA/ACS the
     * queue is usable immediately after IDENTIFY; no SET FEATURES
     * enable command is required (same as modern libata).  Failure to
     * allocate the per-tag tables/bounce buffers just leaves the port
     * on the legacy path. */
    u32 cap = ahci_hba_read32(p, AHCI_REG_CAP);
    if ((cap & AHCI_CAP_NQS) != 0 && (id[76] & (1u << 8)) != 0) {
        u32 depth = (id[75] & 0x1fu) + 1;
        if (depth > AHCI_NCQ_MAX_TAGS) {
            depth = AHCI_NCQ_MAX_TAGS;
        }
        u32 table_pages =
            (depth * AHCI_NCQ_TABLE_STRIDE + PAGE_SIZE_4K - 1) /
            PAGE_SIZE_4K;
        uintptr_t tphys = pmm_alloc_contig(table_pages, 1);
        uintptr_t bphys =
            tphys ? pmm_alloc_contig(depth * AHCI_BOUNCE_PAGES, 1) : 0;
        if (tphys != 0 && bphys != 0) {
            p->ncq_tables_phys = tphys;
            p->ncq_tables = (struct ahci_cmd_table *)(uintptr_t)
                vmm_phys_to_virt((phys_addr_t)tphys);
            memset(p->ncq_tables, 0, depth * AHCI_NCQ_TABLE_STRIDE);
            p->ncq_bounce_phys = bphys;
            p->ncq_bounce_virt = (void *)(uintptr_t)
                vmm_phys_to_virt((phys_addr_t)bphys);
            memset(p->ncq_bounce_virt, 0,
                   depth * AHCI_BOUNCE_PAGES * PAGE_SIZE_4K);
            spinlock_init(&p->ncq_lock);
            p->ncq_depth = depth;
            printf("ahci: port %u: NCQ depth %u\n", port_index, depth);
        }
    }

    p->used = true;
    return 0;
}

static void ahci_enable_interrupts(struct pci_device *dev,
                                   volatile u8 *abar);

static int ahci_probe(struct pci_device *dev) {
    if (ahci_ctrl_count >= AHCI_MAX_CTRLS) {
        return -1;
    }

    /* ABAR is BAR5. */
    u32 bar_lo = pci_config_read32(dev->bus, dev->slot, dev->func, 0x24);
    if ((bar_lo & 1u) != 0) {
        return -1;                      /* I/O BAR, not MMIO */
    }
    u64 abar_phys = (u64)(bar_lo & ~0xfu);
    if (((bar_lo >> 1) & 3u) == 2u) {    /* 64-bit BAR */
        u32 bar_hi = pci_config_read32(dev->bus, dev->slot, dev->func, 0x28);
        abar_phys |= (u64)(bar_hi & ~0xfu) << 32;
    }
    if (abar_phys == 0) {
        return -1;
    }

    pci_enable_memory(dev);
    pci_enable_bus_master(dev);
    pci_disable_interrupts(dev);        /* INTx off; MSI-X enabled below */

    uintptr_t mmio = vmm_map_mmio((phys_addr_t)abar_phys, 0x4000);
    if (mmio == 0) {
        return -1;
    }
    volatile u8 *abar = (volatile u8 *)mmio;

    /* Reset the HBA, then enable AHCI mode with interrupts off. */
    u32 ghc = *(volatile u32 *)(abar + AHCI_REG_GHC);
    *(volatile u32 *)(abar + AHCI_REG_GHC) = ghc | AHCI_GHC_HR;
    for (u32 spun = 0; spun < AHCI_POLL_LIMIT; spun++) {
        if ((*(volatile u32 *)(abar + AHCI_REG_GHC) & AHCI_GHC_HR) == 0) {
            break;
        }
        go_cpu_relax();
    }
    *(volatile u32 *)(abar + AHCI_REG_IS) = 0xffffffffu;
    *(volatile u32 *)(abar + AHCI_REG_GHC) = AHCI_GHC_AE;

    u32 cap = *(volatile u32 *)(abar + AHCI_REG_CAP);
    u32 pi = *(volatile u32 *)(abar + AHCI_REG_PI);
    u32 nports = (cap & 0x1fu) + 1;
    if (nports > AHCI_MAX_PORTS_PER_CTRL) {
        nports = AHCI_MAX_PORTS_PER_CTRL;
    }

    bool any = false;
    for (u32 i = 0; i < nports; i++) {
        if ((pi & (1u << i)) == 0) {
            continue;
        }
        if (ahci_port_count >= AHCI_MAX_PORTS) {
            break;
        }
        struct ahci_port *p = &ahci_ports[ahci_port_count];
        if (ahci_port_init(p, dev, abar, i) < 0) {
            memset(p, 0, sizeof(*p));
            continue;
        }
        unsigned disk_no = ahci_port_count;
        ahci_port_count++;
        char name[16];
        snprintf(name, sizeof(name), "ahci%u", disk_no);
        disk_add(name, p->sector_count, p->sector_size, p,
                 ahci_disk_read, ahci_disk_write);
        printf("ahci: port %u: %llu sectors x %u bytes (%s)\n", i,
               (unsigned long long)p->sector_count, p->sector_size, name);
        any = true;
    }

    ahci_ctrl_count++;
    if (!any) {
        printf("ahci: controller %02x:%02x.%x has no usable disks\n",
               dev->bus, dev->slot, dev->func);
        return -1;
    }
    ahci_enable_interrupts(dev, abar);
    return 0;
}

/* Per-controller ISR: drain PxIS of every port on this HBA into the
 * per-port shadow (so TFES survives the write-clear) and post the
 * port semaphore.  Waiters re-check PxCI themselves. */
static void ahci_irq_handler(u32 irq, struct interrupt_frame *frame,
                             void *arg) {
    (void)irq;
    (void)frame;
    struct ahci_port *first = (struct ahci_port *)arg;
    volatile u8 *abar = first->abar;
    if ((*(volatile u32 *)(abar + AHCI_REG_IS)) == 0) {
        return;
    }
    for (u32 i = 0; i < AHCI_MAX_PORTS; i++) {
        struct ahci_port *p = &ahci_ports[i];
        if (!p->used || p->abar != abar) {
            continue;
        }
        u32 is = ahci_px_read32(p, AHCI_PX_IS);
        if (is != 0) {
            p->is_shadow |= is;
            ahci_px_write32(p, AHCI_PX_IS, is); /* W1C */
            if (sched_ready()) {
                sem_up(&p->done_sem);
            }
        }
    }
}

static void ahci_enable_interrupts(struct pci_device *dev,
                                   volatile u8 *abar) {
    struct ahci_port *first = 0;
    for (u32 i = 0; i < AHCI_MAX_PORTS; i++) {
        if (ahci_ports[i].used && ahci_ports[i].abar == abar) {
            first = &ahci_ports[i];
            break;
        }
    }
    if (first == 0) {
        return;
    }
    u32 vectors[1];
    u32 nvec = 0;
    u32 vector = 0;
    if (pci_msix_enable(dev, 1, vectors, &nvec) == 0 && nvec > 0) {
        vector = vectors[0];
    } else {
        vector = pci_msi_enable(dev);
    }
    if (vector == 0) {
        printf("ahci: no MSI-X/MSI available, staying polled\n");
        return;
    }
    if (irq_install(vector - IRQ_BASE, ahci_irq_handler, first) != 0) {
        printf("ahci: irq_install failed\n");
        return;
    }
    for (u32 i = 0; i < AHCI_MAX_PORTS; i++) {
        struct ahci_port *p = &ahci_ports[i];
        if (!p->used || p->abar != abar) {
            continue;
        }
        ahci_px_write32(p, AHCI_PX_IS, 0xffffffffu);
        ahci_px_write32(p, AHCI_PX_IE, AHCI_PXIE_DHRS | AHCI_IS_TFES);
        p->irqs_on = true;
    }
    u32 ghc = *(volatile u32 *)(abar + AHCI_REG_GHC);
    *(volatile u32 *)(abar + AHCI_REG_GHC) = ghc | AHCI_GHC_IE;
    if (dev->msix_table != 0) {
        pci_msix_unmask(dev, 0);
    }
    printf("ahci: interrupts enabled (vector 0x%x)\n", vector);
}

static struct pci_driver ahci_driver = {
    .name = "ahci",
    .class_mask = 0xffffffu,
    .class_value = (0x01u << 16) | (0x06u << 8) | 0x01u, /* mass storage / SATA / AHCI */
    .probe = ahci_probe,
};

void ahci_driver_init(void) {
    pci_register_driver(&ahci_driver);
}
