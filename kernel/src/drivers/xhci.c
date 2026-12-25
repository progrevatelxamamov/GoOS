/*
 * USB xHCI host controller driver.
 *
 * Bring-up: PCI discovery (class 0x0c subclass 0x03 prog-if 0x30),
 * capability decoding, halt/reset, DCBAA, scratchpad buffers,
 * command ring, event ring behind a 1-segment ERST.  Enumeration
 * polls (pre-scheduler); after sched_init() the interrupter is
 * enabled (MSI-X/MSI) and transfer waits block on a semaphore the
 * ISR posts — with a timed fallback re-poll if a wakeup is lost.
 *
 * Enumeration (per connected root-hub port):
 *   port reset -> speed from PORTSC -> Enable Slot -> Address Device
 *   (slot + EP0 contexts) -> device descriptor -> full configuration
 *   descriptor -> Configure Endpoint for every non-control endpoint
 *   -> Set Configuration.
 *
 * Class drivers on top of the generic control/bulk/interrupt
 * transfer machinery:
 *   - Mass storage (BOT/SCSI transparent, class 08 proto 50, and
 *     UAS proto 62 with a status-pipe IU state machine): INQUIRY /
 *     TEST UNIT READY / READ CAPACITY(10) / READ(10) / WRITE(10),
 *     registered with the block layer as usbN.
 *   - HID boot keyboard (class 03 subclass 01 proto 01): a poll
 *     thread started after sched_init() watches the interrupt-IN
 *     endpoint and injects translated characters into the console
 *     stdin queue (shared with the PS/2 driver).
 *
 * All transfers are synchronous and event-matched: the caller posts
 * TRBs, rings the doorbell, then waits for the Transfer Event whose
 * TRB pointer matches.  Events for other transfers are parked in a
 * small per-controller pending list, so the HID poll thread and
 * block-layer reads can interleave safely.  A per-controller spin
 * lock (interrupts stay enabled) covers each ring/doorbell/event
 * critical section; a per-device lock serializes storage sequences
 * (BOT CBW/CSW or UAS Command/Status IUs).
 *
 * Register/TRB/context layouts follow the xHCI 1.2 spec (constant
 * values cross-checked against Linux drivers/usb/host/xhci.h).
 * Hubs get a hub class driver: per-port POWER/RESET via class
 * requests, then recursive enumeration of downstream devices with
 * slot-context route strings (and TT fields behind HS hubs).
 * Depth is capped at 3 hub levels; USB3 hub link training beyond
 * the root ports is not handled.
 */

#include <drivers/xhci.h>
#include <drivers/ps2kbd.h>
#include <pci.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <arch/x86/timer.h>
#include <arch/x86/interrupt.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>
#include <mm/heap.h>
#include <disk.h>
#include <sched.h>

/* Capability registers (BAR0 + 0x00). */
#define XHCI_CAP_LENGTH   0x00
#define XHCI_HCS_PARAMS1  0x04
#define XHCI_HCS_PARAMS2  0x08
#define XHCI_HCC_PARAMS1  0x10
#define XHCI_DB_OFF       0x14
#define XHCI_RT_OFF       0x18

/* Operational registers (BAR0 + CAPLENGTH). */
#define XHCI_OP_USBCMD    0x00
#define XHCI_OP_USBSTS    0x04
#define XHCI_OP_CRCR_LO   0x18
#define XHCI_OP_CRCR_HI   0x1c
#define XHCI_OP_DCBAAP_LO 0x30
#define XHCI_OP_DCBAAP_HI 0x34
#define XHCI_OP_CONFIG    0x38
#define XHCI_OP_PORT_BASE 0x400

#define XHCI_USBCMD_RUN   (1u << 0)
#define XHCI_USBCMD_RESET (1u << 1)
#define XHCI_USBCMD_INTE  (1u << 2)

#define XHCI_USBSTS_HALTED (1u << 0)
#define XHCI_USBSTS_CNR    (1u << 11)

/* Interrupter 0 registers (runtime base + 0x20). */
#define XHCI_RT_IMAN      0x20
#define XHCI_RT_IMOD      0x24
#define XHCI_RT_ERSTSZ    0x28
#define XHCI_RT_ERSTBA_LO 0x30
#define XHCI_RT_ERSTBA_HI 0x34
#define XHCI_RT_ERDP_LO   0x38
#define XHCI_RT_ERDP_HI   0x3c

/* PORTSC bits. */
#define XHCI_PORT_CONNECT (1u << 0)
#define XHCI_PORT_PE      (1u << 1)
#define XHCI_PORT_RESET   (1u << 4)
#define XHCI_PORT_POWER   (1u << 9)
#define XHCI_PORT_SPEED_MASK (0xfu << 10)
#define XHCI_PORT_LINK_STROBE (1u << 16)
#define XHCI_PORT_CHANGE_MASK ((1u << 17) | (1u << 18) | (1u << 19) | \
                               (1u << 20) | (1u << 21) | (1u << 22) | (1u << 23))
#define XHCI_PORT_WR      (1u << 31)

/* PORTSC device speeds. */
#define XHCI_SPEED_UNDEF 0u
#define XHCI_SPEED_FS    1u
#define XHCI_SPEED_LS    2u
#define XHCI_SPEED_HS    3u
#define XHCI_SPEED_SS    4u
#define XHCI_SPEED_SSP   5u

/* TRB types (dw3 bits 15:10).  Values per xHCI spec Table 6-4,
 * cross-checked with Linux xhci.h. */
#define XHCI_TRB_NORMAL       1
#define XHCI_TRB_SETUP        2
#define XHCI_TRB_DATA         3
#define XHCI_TRB_STATUS       4
#define XHCI_TRB_LINK         6
#define XHCI_TRB_ENABLE_SLOT  9
#define XHCI_TRB_ADDR_DEV     11
#define XHCI_TRB_CONFIG_EP    12
#define XHCI_TRB_CMD_COMPLETE 33
#define XHCI_TRB_TRANSFER     32

/* Normal/Setup/Data TRB dw3 bits. */
#define XHCI_TRB_CYCLE (1u << 0)
#define XHCI_TRB_ISP   (1u << 2)
#define XHCI_TRB_CHAIN (1u << 4)
#define XHCI_TRB_IOC   (1u << 5)
#define XHCI_TRB_IDT   (1u << 6)

/* Transfer event completion codes (dw2 bits 31:24). */
#define XHCI_COMP_SUCCESS      1
#define XHCI_COMP_STALL        6
#define XHCI_COMP_SHORT_PACKET 13

/* Endpoint context type values (ep_info2 bits 5:3). */
#define XHCI_EP_TYPE_BULK_OUT 2u
#define XHCI_EP_TYPE_INT_OUT  3u
#define XHCI_EP_TYPE_CTRL     4u
#define XHCI_EP_TYPE_BULK_IN  6u
#define XHCI_EP_TYPE_INT_IN   7u

/* USB transfer types (descriptor bAttributes bits 1:0). */
#define XHCI_XFER_CTRL 0u
#define XHCI_XFER_BULK 2u
#define XHCI_XFER_INT  3u

#define XHCI_CMD_RING_TRBS    64u
#define XHCI_EVENT_RING_TRBS  64u
#define XHCI_XFER_RING_TRBS   64u
#define XHCI_MAX_CTRLS        2
#define XHCI_MAX_DEVS         16
#define XHCI_MAX_SLOTS_EN     64u
#define XHCI_POLL_LIMIT       50000000u
#define XHCI_PENDING_EVENTS   16
#define XHCI_DMA_PAGES        2u          /* 8 KiB control staging */
#define XHCI_STOR_PAGES       16u         /* 64 KiB BOT data buffer */
#define XHCI_STOR_MAX_SECTORS 128u
#define XHCI_CFG_MAX          8192u

struct xhci_trb {
    u32 dw[4];
} GOPACKED;

struct xhci_erst_entry {
    u32 base_lo;
    u32 base_hi;
    u32 reserved;
    u32 control; /* bit 0: producer cycle state */
} GOPACKED;

struct xhci_ring {
    struct xhci_trb *trbs;
    uintptr_t phys;
    u32 prod;
    u32 cycle;
    u32 size;
};

struct xhci_ep {
    bool valid;
    u8 addr;        /* bEndpointAddress */
    u8 xfer_type;   /* XHCI_XFER_* */
    u16 max_packet;
    u8 interval;
    struct xhci_ring ring;
};

/* Context index == doorbell target: EP0 = 1, EPn OUT = 2n, IN = 2n+1. */
static u32 xhci_ep_id(u8 addr) {
    u32 num = addr & 0x0fu;
    if (num == 0) {
        return 1;
    }
    return num * 2u + ((addr >> 7) & 1u);
}

struct xhci_dev {
    bool used;
    struct xhci_ctrl *ctrl;
    u32 slot;
    u32 port; /* root-hub port number for slot ctx (0 when behind a hub) */
    u32 speed;
    u32 route;    /* slot ctx route string (0 at the root hub) */
    u32 tt_slot;  /* TT slot id (0 = no TT) */
    u32 tt_port;
    u32 tt_think;
    u8 hub_nbr;   /* hub: downstream port count */
    u8 hub_think; /* hub: TT think time (wHubCharacteristics[6:5]) */
    bool hub_pps; /* hub: per-port power switching */
    struct xhci_ep eps[32]; /* indexed by ep_id; slot 0 unused */

    void *devctx_virt;
    uintptr_t devctx_phys;
    void *inctx_virt;
    uintptr_t inctx_phys;
    void *dma_buf;          /* control-transfer staging (8 KiB) */
    uintptr_t dma_phys;
    void *stor_buf;         /* BOT data (64 KiB, lazy) */
    uintptr_t stor_phys;

    u16 vid;
    u16 pid;
    u8 dev_class;
    u8 config_value;

    /* Mass storage (BOT). */
    volatile u32 op_lock;
    u32 stor_bulk_out;      /* ep_id, 0 = none */
    u32 stor_bulk_in;
    u8 stor_iface;
    u32 stor_tag;
    u64 stor_sectors;
    u32 stor_block_size;

    /* UAS (mass-storage proto 0x62) pipes, by ep_id; 0 = absent.
     * Roles come from Pipe Usage descriptors (type 0x24 subtype 0x01)
     * with a descriptor-order heuristic as fallback. */
    bool stor_uas;
    u32 uas_cmd_ep;
    u32 uas_status_ep;
    u32 uas_data_in_ep;
    u32 uas_data_out_ep;
    u16 uas_next_tag;

    /* HID boot keyboard. */
    u32 hid_ep;             /* ep_id of interrupt-IN, 0 = none */
    u8 hid_iface;
    void *hid_buf;
    uintptr_t hid_buf_phys;
    u8 hid_prev[8];
};

struct xhci_pending {
    u64 trb_ptr;
    u32 code;
    u32 residual;
    u32 slot;
    bool valid;
};

struct xhci_ctrl {
    struct pci_device *dev;
    volatile u8 *mmio;
    volatile u8 *op_base;
    volatile u8 *rt_base;
    volatile u8 *db_base;
    u32 max_slots;
    u32 max_ports;
    u32 max_scratch;
    bool ac64;
    bool ppc;

    void *dcbaa_virt;
    uintptr_t dcbaa_phys;
    void *scratch_virt;
    uintptr_t scratch_phys;

    struct xhci_ring cmd_ring;
    struct xhci_trb *event_ring;
    uintptr_t event_ring_phys;
    struct xhci_erst_entry *erst;
    uintptr_t erst_phys;
    u32 event_consumer;
    u32 event_cycle;

    volatile u32 lock; /* atomic spin, IRQs stay enabled */
    struct xhci_pending pending[XHCI_PENDING_EVENTS];

    struct semaphore evt_sem; /* posted by the ISR per event burst */
    bool irqs_on;             /* MSI-X/MSI enabled (post-sched) */

    bool used;
};

static struct xhci_ctrl xhci_ctrls[XHCI_MAX_CTRLS];
static struct xhci_dev xhci_devs[XHCI_MAX_DEVS];
static u32 xhci_ctrl_count;
static u32 xhci_disk_count; /* usbN naming, across controllers */

/* ------------------------------------------------------------------ */
/* Small helpers                                                       */
/* ------------------------------------------------------------------ */

static u32 xhci_read32(volatile u8 *base, u32 off) {
    return *(volatile u32 *)(base + off);
}

static void xhci_write32(volatile u8 *base, u32 off, u32 val) {
    *(volatile u32 *)(base + off) = val;
}

static void xhci_ctrl_lock(struct xhci_ctrl *c) {
    while (__atomic_exchange_n(&c->lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        go_cpu_relax();
    }
}

static void xhci_ctrl_unlock(struct xhci_ctrl *c) {
    __atomic_store_n(&c->lock, 0u, __ATOMIC_RELEASE);
}

static void xhci_dev_lock(struct xhci_dev *d) {
    while (__atomic_exchange_n(&d->op_lock, 1u, __ATOMIC_ACQUIRE) != 0) {
        go_cpu_relax();
    }
}

static void xhci_dev_unlock(struct xhci_dev *d) {
    __atomic_store_n(&d->op_lock, 0u, __ATOMIC_RELEASE);
}

static void *xhci_alloc_pages(u32 pages, uintptr_t *phys_out) {
    uintptr_t phys = pmm_alloc_contig(pages, 1);
    if (phys == 0) {
        return 0;
    }
    void *virt = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    memset(virt, 0, (size_t)pages * PAGE_SIZE_4K);
    *phys_out = phys;
    return virt;
}

static void *xhci_alloc_page(uintptr_t *phys_out) {
    return xhci_alloc_pages(1, phys_out);
}

static int xhci_wait_status(struct xhci_ctrl *c, u32 mask, u32 want) {
    for (u32 spun = 0; spun < XHCI_POLL_LIMIT; spun++) {
        u32 sts = xhci_read32(c->op_base, XHCI_OP_USBSTS);
        if ((sts & mask) == want) {
            return 0;
        }
        go_cpu_relax();
    }
    return -1;
}

static const char *xhci_port_speed_name(u32 speed) {
    switch (speed) {
    case 0: return "undefined";
    case 1: return "full-speed";
    case 2: return "low-speed";
    case 3: return "high-speed";
    case 4: return "super-speed";
    case 5: return "super-speed-plus";
    default: return "unknown";
    }
}

/* EP0 max packet size by negotiated speed (spec defaults; the
 * device-reported bMaxPacketSize0 is only ever <= these for HS/SS,
 * and for FS/LS a larger host value is the safe direction). */
static u16 xhci_ep0_max_packet(u32 speed) {
    switch (speed) {
    case XHCI_SPEED_LS: return 8;
    case XHCI_SPEED_FS: return 64;
    case XHCI_SPEED_HS: return 64;
    default:            return 512; /* SS / SSP */
    }
}

/* ------------------------------------------------------------------ */
/* Rings and events                                                    */
/* ------------------------------------------------------------------ */

static int xhci_ring_init(struct xhci_ring *r, u32 size) {
    memset(r, 0, sizeof(*r));
    struct xhci_trb *trbs = (struct xhci_trb *)xhci_alloc_page(&r->phys);
    if (trbs == 0) {
        return -1;
    }
    r->trbs = trbs;
    r->size = size;
    r->prod = 0;
    r->cycle = 1;
    /* Link TRB in the last slot, toggle cycle on wrap. */
    struct xhci_trb *link = &trbs[size - 1];
    link->dw[0] = (u32)(r->phys & 0xffffffffu);
    link->dw[1] = (u32)((u64)r->phys >> 32);
    link->dw[2] = 0;
    link->dw[3] = 1u | (1u << 1) | (XHCI_TRB_LINK << 10);
    return 0;
}

/* Append one TRB; returns its physical address (event match key). */
static u64 xhci_ring_put(struct xhci_ring *r, u32 dw0, u32 dw1, u32 dw2,
                         u32 dw3_no_cycle) {
    if (r->prod >= r->size - 1) {
        r->prod = 0;
        r->cycle ^= 1u;
    }
    u32 idx = r->prod;
    struct xhci_trb *trb = &r->trbs[idx];
    trb->dw[0] = dw0;
    trb->dw[1] = dw1;
    trb->dw[2] = dw2;
    trb->dw[3] = dw3_no_cycle | r->cycle;
    go_compiler_barrier();
    fence();
    r->prod++;
    return (u64)r->phys + (u64)idx * sizeof(struct xhci_trb);
}

static void xhci_event_consumed(struct xhci_ctrl *c) {
    c->event_consumer++;
    if (c->event_consumer >= XHCI_EVENT_RING_TRBS) {
        c->event_consumer = 0;
        c->event_cycle ^= 1;
    }
    u64 ptr = (u64)c->event_ring_phys +
              (u64)c->event_consumer * sizeof(struct xhci_trb);
    /* EHB (bit 3) tells the HC the handler is done with the ring. */
    xhci_write32(c->rt_base, XHCI_RT_ERDP_LO, (u32)(ptr & 0xffffffffu) | (1u << 3));
    xhci_write32(c->rt_base, XHCI_RT_ERDP_HI, (u32)(ptr >> 32));
}

struct xhci_event {
    u64 ptr;
    u32 code;
    u32 residual;
    u32 type;
    u32 slot;
};

/* Pop one event if the HC has produced one.  Caller holds c->lock. */
static int xhci_event_try_pop(struct xhci_ctrl *c, struct xhci_event *ev) {
    volatile u32 *dw = (volatile u32 *)((u8 *)c->event_ring +
                                 c->event_consumer * sizeof(struct xhci_trb));
    u32 dw3 = dw[3];
    if ((dw3 & 1u) != c->event_cycle) {
        return 0;
    }
    ev->ptr = (u64)dw[0] | ((u64)dw[1] << 32);
    ev->code = (dw[2] >> 24) & 0xffu;
    ev->residual = dw[2] & 0xffffffu;
    ev->type = (dw3 >> 10) & 0x3fu;
    ev->slot = (dw3 >> 24) & 0xffu;
    go_compiler_barrier();
    xhci_event_consumed(c);
    return 1;
}

/* Drain all available Transfer/Command events into the pending list.
 * Caller holds c->lock. */
static void xhci_pump_events(struct xhci_ctrl *c) {
    struct xhci_event ev;
    u32 guard = XHCI_EVENT_RING_TRBS * 2;
    while (guard-- != 0 && xhci_event_try_pop(c, &ev) != 0) {
        if (ev.type != XHCI_TRB_TRANSFER && ev.type != XHCI_TRB_CMD_COMPLETE) {
            continue; /* port-status etc.: not ours to track */
        }
        u32 slot = XHCI_PENDING_EVENTS;
        for (u32 i = 0; i < XHCI_PENDING_EVENTS; i++) {
            if (!c->pending[i].valid) {
                slot = i;
                break;
            }
        }
        if (slot == XHCI_PENDING_EVENTS) {
            continue; /* pending full: event lost, waiter will time out */
        }
        c->pending[slot].trb_ptr = ev.ptr;
        c->pending[slot].code = ev.code;
        c->pending[slot].residual = ev.residual;
        c->pending[slot].slot = ev.slot;
        c->pending[slot].valid = true;
    }
}

static int xhci_pending_take(struct xhci_ctrl *c, u64 ptr, u32 *code,
                             u32 *residual) {
    for (u32 i = 0; i < XHCI_PENDING_EVENTS; i++) {
        if (c->pending[i].valid && c->pending[i].trb_ptr == ptr) {
            *code = c->pending[i].code;
            if (residual != 0) {
                *residual = c->pending[i].residual;
            }
            c->pending[i].valid = false;
            return 1;
        }
    }
    return 0;
}

/* Wait for the event matching trb_ptr.  The controller lock is only
 * held for brief pump/scan sections so other transfers proceed.
 * Returns completion code, or -1 on timeout. */
static int xhci_wait_event(struct xhci_ctrl *c, u64 trb_ptr, u32 spins,
                           u32 *residual_out) {
    if (c->irqs_on && sched_ready()) {
        /* Blocking mode: sleep until the ISR posts evt_sem (or a
         * short timeout expires — covers a stolen/lost token), then
         * re-pump the event ring and re-scan the pending list. */
        for (u32 iter = 0; iter < 500; iter++) {
            xhci_ctrl_lock(c);
            xhci_pump_events(c);
            u32 code = 0;
            u32 residual = 0;
            int found = xhci_pending_take(c, trb_ptr, &code, &residual);
            xhci_ctrl_unlock(c);
            if (found) {
                if (residual_out != 0) {
                    *residual_out = residual;
                }
                return (int)code;
            }
            (void)sem_down_timeout(&c->evt_sem, 2);
        }
        xhci_ctrl_lock(c);
        xhci_pump_events(c);
        u32 code = 0;
        u32 residual = 0;
        int found = xhci_pending_take(c, trb_ptr, &code, &residual);
        xhci_ctrl_unlock(c);
        if (found) {
            if (residual_out != 0) {
                *residual_out = residual;
            }
            return (int)code;
        }
        return -1;
    }
    for (u32 spun = 0; spun < spins; spun++) {
        xhci_ctrl_lock(c);
        xhci_pump_events(c);
        u32 code = 0;
        u32 residual = 0;
        int found = xhci_pending_take(c, trb_ptr, &code, &residual);
        xhci_ctrl_unlock(c);
        if (found) {
            if (residual_out != 0) {
                *residual_out = residual;
            }
            return (int)code;
        }
        go_cpu_relax();
    }
    /* One last scan after the spin budget. */
    xhci_ctrl_lock(c);
    xhci_pump_events(c);
    u32 code = 0;
    u32 residual = 0;
    int found = xhci_pending_take(c, trb_ptr, &code, &residual);
    xhci_ctrl_unlock(c);
    if (found) {
        if (residual_out != 0) {
            *residual_out = residual;
        }
        return (int)code;
    }
    return -1;
}

static void xhci_doorbell(struct xhci_ctrl *c, u32 slot, u32 ep_id) {
    xhci_write32(c->db_base, slot * 4u, ep_id);
}

/* Issue one command-ring TRB and wait for its completion event.
 * Returns the completion code (1 = success) or -1 on timeout.
 * For Enable Slot the assigned slot ID arrives in the completion
 * event; when slot_out is non-NULL it receives it. */

static int xhci_command(struct xhci_ctrl *c, u32 type, u64 ptr, u32 slot_id,
                        u32 *slot_out) {
    xhci_ctrl_lock(c);
    u64 trb_phys = xhci_ring_put(&c->cmd_ring, (u32)(ptr & 0xffffffffu),
                                 (u32)(ptr >> 32), 0,
                                 (type << 10) | (slot_id << 24));
    xhci_doorbell(c, 0, 0);
    xhci_ctrl_unlock(c);

    /* Wait, additionally capturing the event slot when it arrives. */
    for (u32 spun = 0; spun < XHCI_POLL_LIMIT; spun++) {
        xhci_ctrl_lock(c);
        xhci_pump_events(c);
        u32 code = 0;
        u32 ev_slot = 0;
        int found = 0;
        for (u32 i = 0; i < XHCI_PENDING_EVENTS; i++) {
            if (c->pending[i].valid && c->pending[i].trb_ptr == trb_phys) {
                code = c->pending[i].code;
                ev_slot = c->pending[i].slot;
                c->pending[i].valid = false;
                found = 1;
                break;
            }
        }
        xhci_ctrl_unlock(c);
        if (found) {
            if (slot_out != 0) {
                *slot_out = ev_slot;
            }
            return (int)code;
        }
        go_cpu_relax();
    }
    return -1;
}

/* ------------------------------------------------------------------ */
/* Contexts                                                            */
/* ------------------------------------------------------------------ */

static u32 xhci_ctx_size(struct xhci_ctrl *c) {
    return c->ac64 ? 64u : 32u;
}

/* Input-context context area starts after the 32-byte control segment. */
static u32 *xhci_inctx_ctx(struct xhci_dev *d, u32 idx) {
    u32 stride = xhci_ctx_size(d->ctrl);
    return (u32 *)((u8 *)d->inctx_virt + 32 + idx * stride);
}

static void xhci_fill_slot_ctx(u32 *ctx, struct xhci_dev *d, u32 last_ctx) {
    /* dw0: route string | speed[23:20] | context entries[31:27] */
    ctx[0] = d->route | (d->speed << 20) | (last_ctx << 27);
    /* dw1: max exit latency 0 | root hub port[23:16] */
    ctx[1] = (d->port << 16);
    /* dw2: TT slot[7:0] | TT port[15:8] | TT think time[17:16] */
    ctx[2] = d->tt_slot | (d->tt_port << 8) | (d->tt_think << 16);
    ctx[3] = 0; /* device state */
}

static void xhci_build_ep_ctx(u32 *ctx, u32 ep_type, u16 max_packet,
                              u8 interval, u64 ring_phys) {
    ctx[0] = ((u32)interval << 16); /* state 0, mult 0, streams 0 */
    ctx[1] = (ep_type << 3) | ((u32)max_packet << 16);
    ctx[2] = (u32)(ring_phys & 0xffffffffu) | 1u; /* cycle state */
    ctx[3] = (u32)(ring_phys >> 32);
    ctx[4] = max_packet; /* avg TRB length (tx_info) */
}

/* ------------------------------------------------------------------ */
/* Generic transfers                                                   */
/* ------------------------------------------------------------------ */

static bool xhci_code_ok(int code) {
    return code == XHCI_COMP_SUCCESS || code == XHCI_COMP_SHORT_PACKET;
}

/* One Normal-TRB transfer on a bulk/interrupt endpoint.
 * buf_phys must be DMA memory.  Returns 0 on success (code 1/13),
 * -1 otherwise; *actual (if non-NULL) receives bytes transferred,
 * *code_out (if non-NULL) the raw completion code. */
static int xhci_xfer_raw(struct xhci_dev *d, u32 ep_id, u64 buf_phys, u32 len,
                         bool dir_in, u32 spins, u32 *actual, int *code_out) {
    struct xhci_ctrl *c = d->ctrl;
    struct xhci_ep *ep = &d->eps[ep_id];
    if (!ep->valid) {
        return -1;
    }
    xhci_ctrl_lock(c);
    u64 trb_phys = xhci_ring_put(&ep->ring, (u32)(buf_phys & 0xffffffffu),
                                 (u32)(buf_phys >> 32), len,
                                 (XHCI_TRB_NORMAL << 10) | XHCI_TRB_IOC |
                                 XHCI_TRB_ISP | (dir_in ? (1u << 16) : 0u));
    xhci_doorbell(c, d->slot, ep_id);
    xhci_ctrl_unlock(c);

    u32 residual = 0;
    int code = xhci_wait_event(c, trb_phys, spins, &residual);
    if (actual != 0) {
        *actual = (len >= residual) ? (len - residual) : 0;
    }
    if (code_out != 0) {
        *code_out = code;
    }
    return xhci_code_ok(code) ? 0 : -1;
}

/* Control transfer: setup[8] already packed by the caller.
 * data (if any) lives in DMA memory at data_phys and is relayed into
 * the caller's buffer by the caller when dir_in; len bytes total. */
static int xhci_control_xfer(struct xhci_dev *d, const u8 setup[8],
                             u64 data_phys, u32 len, bool dir_in,
                             u32 spins, u32 *actual) {
    struct xhci_ctrl *c = d->ctrl;
    struct xhci_ep *ep0 = &d->eps[1];
    u32 receipt = 0;

    u32 trt = (len == 0) ? 0u : (dir_in ? 3u : 2u); /* bits 17:16 */
    u32 s0 = (u32)setup[0] | ((u32)setup[1] << 8) | ((u32)setup[2] << 16) |
             ((u32)setup[3] << 24);
    u32 s1 = (u32)setup[4] | ((u32)setup[5] << 8) | ((u32)setup[6] << 16) |
             ((u32)setup[7] << 24);

    xhci_ctrl_lock(c);
    (void)xhci_ring_put(&ep0->ring, s0, s1, len | (trt << 16),
                        (XHCI_TRB_SETUP << 10) | XHCI_TRB_IDT);
    u64 data_ptr = 0;
    if (len != 0) {
        data_ptr = xhci_ring_put(&ep0->ring, (u32)(data_phys & 0xffffffffu),
                                 (u32)(data_phys >> 32), len,
                                 (XHCI_TRB_DATA << 10) | XHCI_TRB_IOC |
                                 XHCI_TRB_ISP | (dir_in ? (1u << 16) : 0u));
    }
    u64 status_ptr = xhci_ring_put(&ep0->ring, 0, 0, 0,
                                   (XHCI_TRB_STATUS << 10) | XHCI_TRB_IOC);
    xhci_doorbell(c, d->slot, 1);
    xhci_ctrl_unlock(c);

    if (len != 0) {
        u32 residual = 0;
        int code = xhci_wait_event(c, data_ptr, spins, &residual);
        receipt = (len >= residual) ? (len - residual) : 0;
        if (!xhci_code_ok(code)) {
            return -1;
        }
    }
    int code = xhci_wait_event(c, status_ptr, spins, 0);
    if (actual != 0) {
        *actual = receipt;
    }
    return xhci_code_ok(code) ? 0 : -1;
}

/* Standard/class control request against interface/ep 0, no data. */
static int xhci_ctrl_nodata(struct xhci_dev *d, u8 bm_req, u8 req, u16 val,
                            u16 idx) {
    u8 setup[8];
    setup[0] = bm_req;
    setup[1] = req;
    setup[2] = (u8)(val & 0xffu);
    setup[3] = (u8)(val >> 8);
    setup[4] = (u8)(idx & 0xffu);
    setup[5] = (u8)(idx >> 8);
    setup[6] = 0;
    setup[7] = 0;
    return xhci_control_xfer(d, setup, 0, 0, false, XHCI_POLL_LIMIT, 0);
}

/* ------------------------------------------------------------------ */
/* BOT mass storage                                                    */
/* ------------------------------------------------------------------ */

#define XHCI_CBW_SIG 0x43425355u /* 'USBC' */
#define XHCI_CSW_SIG 0x53425355u /* 'USBS' */

static u16 rd16le(const u8 *p) {
    return (u16)((u16)p[0] | ((u16)p[1] << 8));
}

static u32 rd32le(const u8 *p) {
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

static u32 rd32be(const u8 *p) {
    return ((u32)p[0] << 24) | ((u32)p[1] << 16) | ((u32)p[2] << 8) | (u32)p[3];
}

static void wr32le(u8 *p, u32 v) {
    p[0] = (u8)(v & 0xffu);
    p[1] = (u8)((v >> 8) & 0xffu);
    p[2] = (u8)((v >> 16) & 0xffu);
    p[3] = (u8)((v >> 24) & 0xffu);
}

static void wr32be(u8 *p, u32 v) {
    p[0] = (u8)(v >> 24);
    p[1] = (u8)(v >> 16);
    p[2] = (u8)(v >> 8);
    p[3] = (u8)(v & 0xffu);
}

static u16 rd16be(const u8 *p) {
    return (u16)(((u16)p[0] << 8) | (u16)p[1]);
}

static void wr16be(u8 *p, u16 v) {
    p[0] = (u8)(v >> 8);
    p[1] = (u8)(v & 0xffu);
}

/* CLEAR_FEATURE(ENDPOINT_HALT) for a bulk endpoint. */
static void xhci_clear_halt(struct xhci_dev *d, u32 ep_id) {
    u16 windex = (u16)(((ep_id & 1u) << 7) | ((ep_id >> 1) & 0xfu));
    (void)xhci_ctrl_nodata(d, 0x02 /* standard, out, endpoint */,
                           1 /* CLEAR_FEATURE */, 0 /* ENDPOINT_HALT */,
                           windex);
}

/* One BOT command.  Data (if any) is exchanged through d->stor_buf,
 * which the caller fills (OUT) or reads (IN) around the call.
 * Caller must hold d->op_lock. */
static int xhci_bot_locked(struct xhci_dev *d, const u8 *cmd, u8 cmd_len,
                           u32 data_len, bool dir_in) {
    u8 *cbw = (u8 *)d->dma_buf;
    memset(cbw, 0, 64);
    wr32le(cbw, XHCI_CBW_SIG);
    wr32le(cbw + 4, ++d->stor_tag);
    wr32le(cbw + 8, data_len);
    cbw[12] = (data_len != 0 && dir_in) ? 0x80u : 0u;
    cbw[13] = 0; /* LUN 0 */
    cbw[14] = cmd_len;
    memcpy(cbw + 15, cmd, cmd_len);

    /* BOT stage machine with stall recovery: a STALL on any stage
     * halts that endpoint; issue CLEAR_FEATURE(ENDPOINT_HALT) —
     * ep_id encodes num*2+dir, which is exactly the wIndex layout.
     * After a data-stage stall the CSW is still read to resync, then
     * the command fails; a stalled CBW/CSW retries the whole CBW.
     * (xHCI also resets the endpoint toggle on ClearFeature via the
     * Halted state handling; a fresh TRB sequence follows.) */
    for (int attempt = 0; attempt < 3; attempt++) {
        int code = 0;
        if (xhci_xfer_raw(d, d->stor_bulk_out, d->dma_phys, 31, false,
                          XHCI_POLL_LIMIT, 0, &code) != 0) {
            if (code == XHCI_COMP_STALL) {
                xhci_clear_halt(d, d->stor_bulk_out);
                continue;
            }
            return -1;
        }
        bool stalled = false;
        if (data_len != 0) {
            u32 epid = dir_in ? d->stor_bulk_in : d->stor_bulk_out;
            if (xhci_xfer_raw(d, epid, d->stor_phys, data_len, dir_in,
                              XHCI_POLL_LIMIT, 0, &code) != 0) {
                if (code == XHCI_COMP_STALL) {
                    stalled = true;
                    xhci_clear_halt(d, epid);
                } else {
                    return -1;
                }
            }
        }
        u8 *csw = (u8 *)d->dma_buf + 128;
        memset(csw, 0, 32);
        if (xhci_xfer_raw(d, d->stor_bulk_in, d->dma_phys + 128, 13, true,
                          XHCI_POLL_LIMIT, 0, &code) != 0) {
            if (code == XHCI_COMP_STALL) {
                xhci_clear_halt(d, d->stor_bulk_in);
                continue; /* device aborted this CBW; retry it */
            }
            return -1;
        }
        if (rd32le(csw) != XHCI_CSW_SIG) {
            return -1;
        }
        if (rd32le(csw + 4) != d->stor_tag) {
            return -1;
        }
        if (stalled) {
            return -1; /* data phase cut short by the device */
        }
        return csw[12] == 0 ? 0 : -1;
    }
    return -1;
}


/* UAS (USB Attached SCSI) information units; layouts match Linux
 * include/linux/usb/uas.h. */
#define XHCI_UAS_IU_COMMAND     0x01u
#define XHCI_UAS_IU_STATUS      0x03u
#define XHCI_UAS_IU_RESPONSE    0x04u
#define XHCI_UAS_IU_READ_READY  0x06u
#define XHCI_UAS_IU_WRITE_READY 0x07u
#define XHCI_UAS_RC_TMF_OK      0x08u
#define XHCI_UAS_IU_BUF_OFF     256u
#define XHCI_UAS_IU_BUF_LEN     512u

/* One UAS command.  Data is exchanged through d->stor_buf exactly
 * like BOT; this drives the status-pipe state machine: READ_READY /
 * WRITE_READY IUs trigger the data phase on the dedicated pipes
 * (announced length at IU offset 4, capped to what remains), STATUS
 * completes the command (SCSI status at offset 6), RESPONSE completes
 * it task-management style.  Stalled pipes are unhalted via
 * CLEAR_FEATURE(ENDPOINT_HALT).  Caller holds d->op_lock.  Tags are
 * never 0 on the wire and increase per command, but (unlike a full
 * UAS host) only one command is outstanding at a time. */
static int xhci_uas_locked(struct xhci_dev *d, const u8 *cmd, u8 cmd_len,
                           u32 data_len, bool dir_in) {
    if (cmd_len > 16 || d->uas_cmd_ep == 0 || d->uas_status_ep == 0) {
        return -1;
    }
    u16 tag = d->uas_next_tag;
    d->uas_next_tag++;
    if (tag == 0) {
        tag = d->uas_next_tag++;
    }
    if (d->uas_next_tag == 0) {
        d->uas_next_tag = 1;
    }

    /* Command IU (32 bytes; our CDBs fit the 16-byte field). */
    u8 *iu = (u8 *)d->dma_buf;
    memset(iu, 0, 32);
    iu[0] = XHCI_UAS_IU_COMMAND;
    wr16be(iu + 2, tag);
    iu[4] = 0; /* SIMPLE_TAG */
    /* iu[6]: CDB bytes beyond 16 (none).  iu[8..15]: LUN 0. */
    memcpy(iu + 16, cmd, cmd_len);

    bool sent = false;
    for (int attempt = 0; attempt < 3 && !sent; attempt++) {
        int code = 0;
        if (xhci_xfer_raw(d, d->uas_cmd_ep, d->dma_phys, 32, false,
                          XHCI_POLL_LIMIT, 0, &code) == 0) {
            sent = true;
        } else if (code == XHCI_COMP_STALL) {
            xhci_clear_halt(d, d->uas_cmd_ep);
        } else {
            return -1;
        }
    }
    if (!sent) {
        return -1;
    }

    u8 *buf = (u8 *)d->dma_buf + XHCI_UAS_IU_BUF_OFF;
    u32 done = 0; /* data bytes moved in this command */
    for (int guard = 0; guard < 64; guard++) {
        u32 actual = 0;
        int code = 0;
        memset(buf, 0, XHCI_UAS_IU_BUF_LEN);
        if (xhci_xfer_raw(d, d->uas_status_ep,
                          d->dma_phys + XHCI_UAS_IU_BUF_OFF,
                          XHCI_UAS_IU_BUF_LEN, true, XHCI_POLL_LIMIT,
                          &actual, &code) != 0) {
            if (code == XHCI_COMP_STALL) {
                xhci_clear_halt(d, d->uas_status_ep);
                continue;
            }
            return -1;
        }
        if (actual < 4 || rd16be(buf + 2) != tag) {
            continue; /* runt or stale IU for an older command */
        }
        switch (buf[0]) {
        case XHCI_UAS_IU_STATUS: {
            u8 status = buf[6];
            if (status != 0) {
                if (actual > 28) {
                    printf("xhci: UAS slot %u SCSI status 0x%02x "
                           "(sense key 0x%02x asc 0x%02x)\n",
                           d->slot, status, buf[18], buf[28]);
                }
                return -1;
            }
            return 0; /* residue ignored, mirroring BOT CSW handling */
        }
        case XHCI_UAS_IU_READ_READY:
        case XHCI_UAS_IU_WRITE_READY: {
            bool rd = buf[0] == XHCI_UAS_IU_READ_READY;
            if (data_len == 0 || rd != dir_in) {
                return -1; /* data phase for a no-data/wrong-dir cmd */
            }
            u32 epid = rd ? d->uas_data_in_ep : d->uas_data_out_ep;
            if (epid == 0) {
                return -1;
            }
            u32 want = rd32be(buf + 4);
            u32 remain = data_len - done;
            if (remain == 0) {
                break; /* spurious extra READY: wait for STATUS */
            }
            if (want == 0 || want > remain) {
                want = remain;
            }
            u32 moved = 0;
            int dcode = 0;
            if (xhci_xfer_raw(d, epid, d->stor_phys + done, want, rd,
                              XHCI_POLL_LIMIT, &moved, &dcode) != 0) {
                if (dcode == XHCI_COMP_STALL) {
                    xhci_clear_halt(d, epid);
                }
                return -1;
            }
            done += moved;
            break;
        }
        case XHCI_UAS_IU_RESPONSE:
            return buf[7] == XHCI_UAS_RC_TMF_OK ? 0 : -1;
        default:
            break; /* unknown IU: keep waiting for STATUS */
        }
    }
    return -1;
}

static int xhci_scsi_cmd(struct xhci_dev *d, const u8 *cmd, u8 cmd_len,
                         u32 data_len, bool dir_in) {
    xhci_dev_lock(d);
    int r = d->stor_uas
                ? xhci_uas_locked(d, cmd, cmd_len, data_len, dir_in)
                : xhci_bot_locked(d, cmd, cmd_len, data_len, dir_in);
    xhci_dev_unlock(d);
    return r;
}

static int usb_disk_read(void *priv, u64 lba, u32 count, void *buf) {
    struct xhci_dev *d = (struct xhci_dev *)priv;
    u8 *out = (u8 *)buf;
    u32 bs = d->stor_block_size ? d->stor_block_size : 512;
    u32 per_op = (XHCI_STOR_PAGES * PAGE_SIZE_4K) / bs;
    if (per_op == 0) {
        return -1;
    }
    while (count != 0) {
        u32 chunk = count < per_op ? count : per_op;
        u8 cmd[10];
        memset(cmd, 0, sizeof(cmd));
        cmd[0] = 0x28; /* READ(10) */
        wr32be(cmd + 2, (u32)lba);
        wr16be(cmd + 7, (u16)chunk);
        if (xhci_scsi_cmd(d, cmd, 10, chunk * bs, true) != 0) {
            return -1;
        }
        memcpy(out, d->stor_buf, (size_t)chunk * bs);
        out += (size_t)chunk * bs;
        lba += chunk;
        count -= chunk;
    }
    return 0;
}

static int usb_disk_write(void *priv, u64 lba, u32 count, const void *buf) {
    struct xhci_dev *d = (struct xhci_dev *)priv;
    const u8 *in = (const u8 *)buf;
    u32 bs = d->stor_block_size ? d->stor_block_size : 512;
    u32 per_op = (XHCI_STOR_PAGES * PAGE_SIZE_4K) / bs;
    if (per_op == 0) {
        return -1;
    }
    while (count != 0) {
        u32 chunk = count < per_op ? count : per_op;
        memcpy(d->stor_buf, in, (size_t)chunk * bs);
        u8 cmd[10];
        memset(cmd, 0, sizeof(cmd));
        cmd[0] = 0x2a; /* WRITE(10) */
        wr32be(cmd + 2, (u32)lba);
        wr16be(cmd + 7, (u16)chunk);
        if (xhci_scsi_cmd(d, cmd, 10, chunk * bs, false) != 0) {
            return -1;
        }
        in += (size_t)chunk * bs;
        lba += chunk;
        count -= chunk;
    }
    return 0;
}

static int xhci_storage_attach(struct xhci_dev *d) {
    printf("xhci: usb storage slot %u via %s\n", d->slot,
           d->stor_uas ? "UAS" : "BOT");
    d->stor_buf = xhci_alloc_pages(XHCI_STOR_PAGES, &d->stor_phys);
    if (d->stor_buf == 0) {
        printf("xhci: usb mass-storage buffer allocation failed\n");
        return -1;
    }
    u8 cmd[16];

    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 0x12; /* INQUIRY */
    cmd[4] = 36;
    (void)xhci_scsi_cmd(d, cmd, 6, 36, true);
    u8 *inq = (u8 *)d->stor_buf;
    printf("xhci: usb storage slot %u: vendor '%.8s' product '%.16s'\n",
           d->slot, inq + 8, inq + 16);

    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 0x00; /* TEST UNIT READY */
    bool ready = false;
    for (int i = 0; i < 10 && !ready; i++) {
        ready = xhci_scsi_cmd(d, cmd, 6, 0, false) == 0;
        if (!ready) {
            timer_sleep_ms(100);
        }
    }
    if (!ready) {
        printf("xhci: usb storage not ready\n");
        return -1;
    }

    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 0x25; /* READ CAPACITY(10) */
    if (xhci_scsi_cmd(d, cmd, 10, 8, true) != 0) {
        printf("xhci: READ CAPACITY failed\n");
        return -1;
    }
    u8 *cap = (u8 *)d->stor_buf;
    d->stor_sectors = (u64)rd32be(cap) + 1u;
    d->stor_block_size = rd32be(cap + 4);
    if (d->stor_block_size == 0) {
        d->stor_block_size = 512;
    }

    char name[16];
    snprintf(name, sizeof(name), "usb%u", xhci_disk_count++);
    if (disk_add(name, d->stor_sectors, d->stor_block_size, d,
                 usb_disk_read, usb_disk_write) == 0) {
        printf("xhci: usb storage registered as %s (%llu sectors x %u B)\n",
               name, (unsigned long long)d->stor_sectors, d->stor_block_size);
        return 0;
    }
    printf("xhci: disk_add(usb) failed\n");
    return -1;
}

/* ------------------------------------------------------------------ */
/* HID boot keyboard                                                   */
/* ------------------------------------------------------------------ */

static void hid_push_str(const char *s) {
    while (*s != 0) {
        ps2kbd_push_char(*s++);
    }
}

static void hid_emit_usage(u8 usage, bool shift, bool ctrl, bool *caps) {
    char c = 0;
    char cs = 0;
    if (usage >= 0x04 && usage <= 0x1d) { /* a..z */
        c = (char)('a' + (usage - 0x04));
        cs = (char)(c - 'a' + 'A');
        if (shift ^ *caps) {
            c = cs;
        }
        if (ctrl && !shift) {
            ps2kbd_push_char((char)(c >= 'A' && c <= 'Z' ? (c - 'A' + 1)
                                                       : (c - 'a' + 1)));
        } else {
            ps2kbd_push_char(c);
        }
        return;
    }
    if (usage >= 0x1e && usage <= 0x26) { /* 1..9 */
        c = (char)('1' + (usage - 0x1e));
        cs = "!@#$%^&*("[usage - 0x1e];
    } else if (usage == 0x27) { /* 0 */
        c = '0';
        cs = ')';
    } else if (usage == 0x39) { /* Caps Lock */
        *caps = !*caps;
        return;
    } else if (usage == 0x4f) { hid_push_str("\033[C"); return; } /* right */
    else if (usage == 0x50) { hid_push_str("\033[D"); return; }   /* left */
    else if (usage == 0x51) { hid_push_str("\033[B"); return; }   /* down */
    else if (usage == 0x52) { hid_push_str("\033[A"); return; }   /* up */
    else if (usage == 0x4a) { hid_push_str("\033[H"); return; }   /* home */
    else if (usage == 0x4d) { hid_push_str("\033[F"); return; }   /* end */
    else if (usage == 0x4b) { hid_push_str("\033[5~"); return; }  /* pgup */
    else if (usage == 0x4e) { hid_push_str("\033[6~"); return; }  /* pgdn */
    else if (usage == 0x49) { hid_push_str("\033[2~"); return; }  /* ins */
    else if (usage == 0x4c) { hid_push_str("\033[3~"); return; }  /* del */
    else if (usage >= 0x59 && usage <= 0x61) { /* keypad 1..9 */
        c = (char)('1' + (usage - 0x59));
        cs = c;
    } else if (usage == 0x62) { c = '0'; cs = '0'; }   /* keypad 0 */
    else if (usage == 0x63) { c = '.'; cs = '.'; }     /* keypad . */
    else if (usage == 0x54) { c = '/'; cs = '/'; }     /* keypad / */
    else if (usage == 0x55) { c = '*'; cs = '*'; }     /* keypad * */
    else if (usage == 0x56) { c = '-'; cs = '-'; }     /* keypad - */
    else if (usage == 0x57) { c = '+'; cs = '+'; }     /* keypad + */
    else if (usage == 0x58) { c = '\n'; cs = '\n'; }   /* keypad enter */
    else {
        switch (usage) {
        case 0x28: c = '\n'; cs = '\n'; break;
        case 0x29: c = 0x1b; cs = 0x1b; break;
        case 0x2a: c = '\b'; cs = '\b'; break;
        case 0x2b: c = '\t'; cs = '\t'; break;
        case 0x2c: c = ' '; cs = ' '; break;
        case 0x2d: c = '-'; cs = '_'; break;
        case 0x2e: c = '='; cs = '+'; break;
        case 0x2f: c = '['; cs = '{'; break;
        case 0x30: c = ']'; cs = '}'; break;
        case 0x31: c = '\\'; cs = '|'; break;
        case 0x33: c = ';'; cs = ':'; break;
        case 0x34: c = '\''; cs = '"'; break;
        case 0x35: c = '`'; cs = '~'; break;
        case 0x36: c = ','; cs = '<'; break;
        case 0x37: c = '.'; cs = '>'; break;
        case 0x38: c = '/'; cs = '?'; break;
        default: return;
        }
    }
    if (c == 0) {
        return;
    }
    if (ctrl && !shift && c >= 'a' && c <= 'z') {
        c = (char)(c - 'a' + 1);
    } else if (shift) {
        c = cs;
    }
    ps2kbd_push_char(c);
}

static bool hid_contains(const u8 *rep, u8 usage) {
    for (int i = 2; i < 8; i++) {
        if (rep[i] == usage) {
            return true;
        }
    }
    return false;
}

static void xhci_hid_thread(void *arg) {
    struct xhci_dev *d = (struct xhci_dev *)arg;
    struct xhci_ctrl *c = d->ctrl;
    bool caps = false;
    u64 posted_ptr = 0;
    bool posted = false;

    for (;;) {
        if (!posted) {
            xhci_ctrl_lock(c);
            posted_ptr = xhci_ring_put(&d->eps[d->hid_ep].ring,
                                       (u32)(d->hid_buf_phys & 0xffffffffu),
                                       (u32)(d->hid_buf_phys >> 32), 8,
                                       (XHCI_TRB_NORMAL << 10) | XHCI_TRB_IOC |
                                       XHCI_TRB_ISP | (1u << 16));
            xhci_doorbell(c, d->slot, d->hid_ep);
            xhci_ctrl_unlock(c);
            posted = true;
        }
        u32 code = 0;
        u32 residual = 0;
        xhci_ctrl_lock(c);
        xhci_pump_events(c);
        int found = xhci_pending_take(c, posted_ptr, &code, &residual);
        xhci_ctrl_unlock(c);
        if (found) {
            posted = false;
            if (xhci_code_ok((int)code)) {
                const u8 *rep = (const u8 *)d->hid_buf;
                u8 mods = rep[0];
                bool shift = (mods & 0x22u) != 0;
                bool ctrl = (mods & 0x11u) != 0;
                for (int i = 2; i < 8; i++) {
                    u8 u = rep[i];
                    if (u != 0 && !hid_contains(d->hid_prev, u)) {
                        hid_emit_usage(u, shift, ctrl, &caps);
                    }
                }
                memcpy(d->hid_prev, rep, 8);
            }
        }
        thread_sleep(5);
    }
}

static int xhci_hid_attach(struct xhci_dev *d) {
    /* Boot protocol + report-on-change idle rate. */
    (void)xhci_ctrl_nodata(d, 0x21, 0x0b, 0, d->hid_iface); /* SET_PROTOCOL */
    (void)xhci_ctrl_nodata(d, 0x21, 0x0a, 0, d->hid_iface); /* SET_IDLE 0 */
    d->hid_buf = xhci_alloc_page(&d->hid_buf_phys);
    if (d->hid_buf == 0) {
        return -1;
    }
    memset(d->hid_prev, 0, sizeof(d->hid_prev));
    printf("xhci: hid keyboard slot %u (poll thread starts after sched_init)\n",
           d->slot);
    return 0;
}

/* Called from main.c after sched_init(): spawns HID poll threads. */
/* Interrupter ISR: the event ring itself is drained by waiters in
 * thread context (under c->lock); the ISR only acknowledges the
 * interrupter and wakes them. */
static void xhci_irq_handler(u32 irq, struct interrupt_frame *frame,
                             void *arg) {
    (void)irq;
    (void)frame;
    struct xhci_ctrl *c = (struct xhci_ctrl *)arg;
    u32 iman = xhci_read32(c->rt_base, XHCI_RT_IMAN);
    if ((iman & 2u) == 0) {
        return;
    }
    /* Keep IE set, write 1 to IP to clear the pending bit. */
    xhci_write32(c->rt_base, XHCI_RT_IMAN, iman | 1u | 2u);
    if (sched_ready()) {
        sem_up(&c->evt_sem);
    }
}

static void xhci_enable_interrupts(struct xhci_ctrl *c) {
    u32 vectors[1];
    u32 nvec = 0;
    u32 vector = 0;
    if (pci_msix_enable(c->dev, 1, vectors, &nvec) == 0 && nvec > 0) {
        vector = vectors[0];
    } else {
        vector = pci_msi_enable(c->dev);
    }
    if (vector == 0) {
        printf("xhci: no MSI-X/MSI available, staying polled\n");
        return;
    }
    if (irq_install(vector - IRQ_BASE, xhci_irq_handler, c) != 0) {
        printf("xhci: irq_install failed\n");
        return;
    }
    xhci_write32(c->rt_base, XHCI_RT_IMOD, 0u); /* no moderation */
    xhci_write32(c->rt_base, XHCI_RT_IMAN, 1u | 2u); /* IE + clear IP */
    if (c->dev->msix_table != 0) {
        pci_msix_unmask(c->dev, 0);
    }
    c->irqs_on = true;
    printf("xhci: interrupter enabled (vector 0x%x)\n", vector);
}

void xhci_after_sched_init(void) {
    for (u32 i = 0; i < XHCI_MAX_CTRLS; i++) {
        if (xhci_ctrls[i].used) {
            xhci_enable_interrupts(&xhci_ctrls[i]);
        }
    }
    for (u32 i = 0; i < XHCI_MAX_DEVS; i++) {
        struct xhci_dev *d = &xhci_devs[i];
        if (d->used && d->hid_ep != 0) {
            thread_create("usbhid", xhci_hid_thread, d, KSTACK_SIZE, true);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Enumeration                                                         */
/* ------------------------------------------------------------------ */

/* Power + reset one port.  Returns 0 once enabled; *speed_out set. */
static int xhci_port_reset(struct xhci_ctrl *c, u32 port, u32 *speed_out) {
    volatile u8 *reg = c->op_base + XHCI_OP_PORT_BASE + (port - 1) * 8;
    u32 v = xhci_read32(reg, 0);
    if ((v & XHCI_PORT_CONNECT) == 0) {
        return -1;
    }
    if (c->ppc && (v & XHCI_PORT_POWER) == 0) {
        xhci_write32(reg, 0, XHCI_PORT_POWER | XHCI_PORT_CHANGE_MASK);
        for (u32 spun = 0; spun < XHCI_POLL_LIMIT; spun++) {
            if ((xhci_read32(reg, 0) & XHCI_PORT_POWER) != 0) {
                break;
            }
            go_cpu_relax();
        }
        v = xhci_read32(reg, 0);
    }

    if ((v & XHCI_PORT_PE) == 0) {
        u32 w = XHCI_PORT_RESET | XHCI_PORT_LINK_STROBE |
                XHCI_PORT_CHANGE_MASK | (v & XHCI_PORT_POWER);
        xhci_write32(reg, 0, w);
        bool ok = false;
        for (u32 spun = 0; spun < XHCI_POLL_LIMIT; spun++) {
            u32 now = xhci_read32(reg, 0);
            if ((now & XHCI_PORT_RESET) == 0 && (now & XHCI_PORT_PE) != 0) {
                ok = true;
                v = now;
                break;
            }
            go_cpu_relax();
        }
        if (!ok) {
            /* USB3 ports may need a warm reset to finish training. */
            xhci_write32(reg, 0, XHCI_PORT_WR | XHCI_PORT_CHANGE_MASK |
                         (v & XHCI_PORT_POWER));
            for (u32 spun = 0; spun < XHCI_POLL_LIMIT; spun++) {
                u32 now = xhci_read32(reg, 0);
                if ((now & XHCI_PORT_PE) != 0) {
                    ok = true;
                    v = now;
                    break;
                }
                go_cpu_relax();
            }
        }
        if (!ok) {
            printf("xhci: port %u reset did not enable\n", port);
            return -1;
        }
    }
    *speed_out = (v >> 10) & 0xfu;
    return 0;
}

/* GET_DESCRIPTOR into the device DMA staging buffer via EP0.
 * Returns bytes received (>=0) or -1.  buf receives a copy. */
static int xhci_get_descriptor(struct xhci_dev *d, u8 dtype, u8 index,
                               u16 length, u8 *buf) {
    u8 setup[8];
    setup[0] = 0x80;
    setup[1] = 6; /* GET_DESCRIPTOR */
    setup[2] = index;
    setup[3] = dtype;
    setup[4] = 0;
    setup[5] = 0;
    setup[6] = (u8)(length & 0xffu);
    setup[7] = (u8)(length >> 8);
    u32 actual = 0;
    if (xhci_control_xfer(d, setup, d->dma_phys, length, true,
                          XHCI_POLL_LIMIT, &actual) != 0) {
        return -1;
    }
    if (buf != (u8 *)d->dma_buf) {
        memcpy(buf, d->dma_buf, actual);
    }
    return (int)actual;
}

/* Fill UAS pipe roles that had no Pipe Usage descriptor from the
 * bulk endpoints seen in descriptor order (OUT: command, data-out;
 * IN: status, data-in — the canonical UAS layout), skipping
 * endpoints already assigned via Pipe Usage. */
static void xhci_uas_resolve(struct xhci_dev *d, const u32 *out_pool,
                             u32 n_out, const u32 *in_pool, u32 n_in) {
    u32 roles[4];
    u32 taken[8];
    u32 ntaken = 0;
    roles[0] = d->uas_cmd_ep;
    roles[1] = d->uas_status_ep;
    roles[2] = d->uas_data_in_ep;
    roles[3] = d->uas_data_out_ep;
    for (u32 i = 0; i < 4; i++) {
        if (roles[i] != 0) {
            taken[ntaken++] = roles[i];
        }
    }
    for (u32 r = 0; r < 4; r++) {
        if (roles[r] != 0) {
            continue;
        }
        const u32 *pool = (r == 0 || r == 3) ? out_pool : in_pool;
        u32 n = (r == 0 || r == 3) ? n_out : n_in;
        for (u32 i = 0; i < n; i++) {
            bool used = false;
            for (u32 j = 0; j < ntaken; j++) {
                if (taken[j] == pool[i]) {
                    used = true;
                    break;
                }
            }
            if (!used) {
                roles[r] = pool[i];
                if (ntaken < 8) {
                    taken[ntaken++] = pool[i];
                }
                break;
            }
        }
    }
    d->uas_cmd_ep = roles[0];
    d->uas_status_ep = roles[1];
    d->uas_data_in_ep = roles[2];
    d->uas_data_out_ep = roles[3];
}

/* Walk a configuration descriptor blob: record every endpoint into
 * d->eps (ring allocation deferred to Configure Endpoint) and flag
 * the mass-storage (BOT and UAS) / HID-boot-keyboard interfaces. */
static void xhci_parse_config(struct xhci_dev *d, const u8 *desc, u32 len) {
    u32 off = 0;
    u8 cur_iface = 0;
    u8 cur_alt = 0;
    u8 cur_class = 0, cur_sub = 0, cur_proto = 0;
    bool have_iface = false;
    /* UAS bulk-endpoint pools for the interface being walked, plus
     * the last endpoint seen (Pipe Usage descriptors follow theirs). */
    u32 pool_out[4], pool_in[4];
    u32 n_out = 0, n_in = 0;
    u32 last_epid = 0;
    bool last_ep_uas = false;

    while (off + 2 <= len) {
        u8 dlen = desc[off];
        u8 dtype = desc[off + 1];
        if (dlen < 2 || off + dlen > len) {
            break;
        }
        if (dtype == 4 && dlen >= 9) { /* INTERFACE */
            if (d->stor_uas) { /* finalize the interface just walked */
                xhci_uas_resolve(d, pool_out, n_out, pool_in, n_in);
            }
            n_out = 0;
            n_in = 0;
            last_ep_uas = false;
            cur_iface = desc[off + 2];
            cur_alt = desc[off + 3];
            cur_class = desc[off + 5];
            cur_sub = desc[off + 6];
            cur_proto = desc[off + 7];
            have_iface = true;
            /* Only the default alternate setting is driven: a UAS
             * interface hiding in altsetting >= 1 (BOT in alt 0, a
             * common bridge layout) is left to the BOT path. */
            if (cur_class == 0x08 && cur_proto == 0x62 && cur_alt == 0) {
                d->stor_uas = true;
                d->stor_iface = cur_iface;
            }
        } else if (dtype == 5 && dlen >= 7 && have_iface) { /* ENDPOINT */
            u8 addr = desc[off + 2];
            u8 attr = desc[off + 3];
            u16 wmax = rd16le(desc + off + 4);
            u8 interval = desc[off + 6];
            u32 size = wmax & 0x7ffu;
            u32 mult = ((wmax >> 11) & 3u) + 1u;
            u32 maxpkt = size * mult;
            u32 epid = xhci_ep_id(addr);
            struct xhci_ep *ep = &d->eps[epid];
            ep->valid = true;
            ep->addr = addr;
            ep->xfer_type = attr & 3u;
            if (maxpkt > 0x7ffu * 3u) {
                maxpkt = 0x7ffu * 3u;
            }
            ep->max_packet = (u16)maxpkt;
            ep->interval = interval;

            bool is_uas_ep = d->stor_uas && cur_class == 0x08 &&
                             cur_proto == 0x62 && cur_alt == 0 &&
                             ep->xfer_type == XHCI_XFER_BULK;
            if (is_uas_ep) {
                if ((addr & 0x80u) != 0) {
                    if (n_in < 4) {
                        pool_in[n_in++] = epid;
                    }
                } else {
                    if (n_out < 4) {
                        pool_out[n_out++] = epid;
                    }
                }
            }
            last_epid = epid;
            last_ep_uas = is_uas_ep;

            if (cur_class == 0x08 && cur_proto == 0x50) { /* BOT storage */
                d->stor_iface = cur_iface;
                if (ep->xfer_type == XHCI_XFER_BULK) {
                    if ((addr & 0x80u) != 0) {
                        d->stor_bulk_in = epid;
                    } else {
                        d->stor_bulk_out = epid;
                    }
                }
            } else if (cur_class == 0x03 && cur_sub == 0x01 &&
                       cur_proto == 0x01) { /* HID boot keyboard */
                if (ep->xfer_type == XHCI_XFER_INT && (addr & 0x80u) != 0) {
                    d->hid_ep = epid;
                    d->hid_iface = cur_iface;
                }
            }
        } else if (dtype == 0x24 && dlen >= 4 && desc[off + 2] == 0x01 &&
                   last_ep_uas) { /* class-specific: Pipe Usage */
            switch (desc[off + 3]) {
            case 1: d->uas_cmd_ep = last_epid; break;
            case 2: d->uas_status_ep = last_epid; break;
            case 3: d->uas_data_in_ep = last_epid; break;
            case 4: d->uas_data_out_ep = last_epid; break;
            default: break;
            }
            last_ep_uas = false; /* one Pipe Usage per endpoint */
        }
        off += dlen;
    }
    if (d->stor_uas) {
        xhci_uas_resolve(d, pool_out, n_out, pool_in, n_in);
    }
}

static int xhci_configure_endpoints(struct xhci_dev *d) {
    struct xhci_ctrl *c = d->ctrl;
    u32 stride = xhci_ctx_size(c);

    memset(d->inctx_virt, 0, PAGE_SIZE_4K);
    u32 *control = (u32 *)d->inctx_virt;
    control[0] = 0; /* drop flags */
    u32 add = 1u << 0; /* slot context */
    u32 last = 1;

    xhci_fill_slot_ctx(xhci_inctx_ctx(d, 0), d, 1);

    for (u32 epid = 2; epid < 32; epid++) {
        struct xhci_ep *ep = &d->eps[epid];
        if (!ep->valid) {
            continue;
        }
        if (xhci_ring_init(&ep->ring, XHCI_XFER_RING_TRBS) != 0) {
            printf("xhci: endpoint ring allocation failed (slot %u)\n",
                   d->slot);
            return -1;
        }
        u32 ep_type;
        bool in = (ep->addr & 0x80u) != 0;
        if (ep->xfer_type == XHCI_XFER_BULK) {
            ep_type = in ? XHCI_EP_TYPE_BULK_IN : XHCI_EP_TYPE_BULK_OUT;
        } else if (ep->xfer_type == XHCI_XFER_INT) {
            ep_type = in ? XHCI_EP_TYPE_INT_IN : XHCI_EP_TYPE_INT_OUT;
        } else {
            ep_type = 0; /* isoch not supported */
            printf("xhci: skipping isoch endpoint %u.%u\n",
                   ep->addr & 0x0fu, in ? 1 : 0);
            continue;
        }
        u32 *ctx = xhci_inctx_ctx(d, epid);
        memset(ctx, 0, stride);
        xhci_build_ep_ctx(ctx, ep_type, ep->max_packet, ep->interval,
                          ep->ring.phys);
        add |= 1u << epid;
        if (epid > last) {
            last = epid;
        }
    }
    control[1] = add;
    xhci_fill_slot_ctx(xhci_inctx_ctx(d, 0), d, last);

    int code = xhci_command(c, XHCI_TRB_CONFIG_EP, d->inctx_phys, d->slot, 0);
    if (code != 1) {
        printf("xhci: Configure Endpoint slot %u code %d\n", d->slot, code);
        return -1;
    }
    return 0;
}

static int xhci_address_device(struct xhci_dev *d) {
    struct xhci_ctrl *c = d->ctrl;
    u32 stride = xhci_ctx_size(c);

    /* Publish the output device context in the DCBAA first. */
    volatile u32 *dcbaa = (volatile u32 *)c->dcbaa_virt;
    dcbaa[d->slot * 2] = (u32)(d->devctx_phys & 0xffffffffu);
    dcbaa[d->slot * 2 + 1] = (u32)((u64)d->devctx_phys >> 32);
    fence();

    memset(d->inctx_virt, 0, PAGE_SIZE_4K);
    u32 *control = (u32 *)d->inctx_virt;
    control[1] = (1u << 0) | (1u << 1); /* slot + EP0 ctx */

    xhci_fill_slot_ctx(xhci_inctx_ctx(d, 0), d, 1);

    struct xhci_ep *ep0ctx = &d->eps[1];
    u32 *ctx = xhci_inctx_ctx(d, 1);
    memset(ctx, 0, stride);
    xhci_build_ep_ctx(ctx, XHCI_EP_TYPE_CTRL, ep0ctx->max_packet, 0,
                      ep0ctx->ring.phys);

    int code = xhci_command(c, XHCI_TRB_ADDR_DEV, d->inctx_phys, d->slot, 0);
    if (code != 1) {
        printf("xhci: Address Device slot %u code %d\n", d->slot, code);
        return -1;
    }
    return 0;
}

/* Forward: enumerate downstream ports of an addressed hub. */
static int xhci_hub_descend(struct xhci_ctrl *c, unsigned index,
                            struct xhci_dev *hub, u32 depth);

static int xhci_enumerate_device(struct xhci_ctrl *c, unsigned index,
                                 u32 route, u32 root_port, u32 tt_slot,
                                 u32 tt_port, u32 tt_think, u32 speed,
                                 u32 depth) {
    u32 slot = 0;
    int code = xhci_command(c, XHCI_TRB_ENABLE_SLOT, 0, 0, &slot);
    if (code != 1 || slot == 0) {
        printf("xhci: Enable Slot completion code %d slot %u\n", code, slot);
        return -1;
    }

    struct xhci_dev *d = 0;
    for (u32 i = 0; i < XHCI_MAX_DEVS; i++) {
        if (!xhci_devs[i].used) {
            d = &xhci_devs[i];
            break;
        }
    }
    if (d == 0) {
        printf("xhci: device pool exhausted\n");
        return -1;
    }
    memset(d, 0, sizeof(*d));
    d->used = true;
    d->ctrl = c;
    d->slot = slot;
    d->port = root_port;
    d->speed = speed;
    d->route = route;
    d->tt_slot = tt_slot;
    d->tt_port = tt_port;
    d->tt_think = tt_think;

    d->devctx_virt = xhci_alloc_page(&d->devctx_phys);
    d->inctx_virt = xhci_alloc_page(&d->inctx_phys);
    d->dma_buf = xhci_alloc_pages(XHCI_DMA_PAGES, &d->dma_phys);
    if (d->devctx_virt == 0 || d->inctx_virt == 0 || d->dma_buf == 0) {
        printf("xhci: device context allocation failed\n");
        d->used = false;
        return -1;
    }
    struct xhci_ep *ep0 = &d->eps[1];
    ep0->valid = true;
    ep0->addr = 0;
    ep0->xfer_type = XHCI_XFER_CTRL;
    ep0->max_packet = xhci_ep0_max_packet(speed);
    if (xhci_ring_init(&ep0->ring, XHCI_XFER_RING_TRBS) != 0) {
        d->used = false;
        return -1;
    }

    if (xhci_address_device(d) != 0) {
        d->used = false;
        return -1;
    }
    printf("xhci: slot %u addressed (route=0x%x depth=%u, %s)\n", slot,
           route, depth, xhci_port_speed_name(speed));

    u8 dev_desc[18];
    int n = xhci_get_descriptor(d, 1 /* DEVICE */, 0, 18, dev_desc);
    if (n < 18) {
        printf("xhci: device descriptor read failed (%d)\n", n);
        return -1;
    }
    d->vid = rd16le(dev_desc + 8);
    d->pid = rd16le(dev_desc + 10);
    d->dev_class = dev_desc[4];
    printf("xhci: device slot %u vid=%04x pid=%04x class=0x%02x maxpkt0=%u\n",
           slot, d->vid, d->pid, d->dev_class, dev_desc[7]);

    u8 cfg_head[9];
    n = xhci_get_descriptor(d, 2 /* CONFIG */, 0, 9, cfg_head);
    if (n < 9) {
        printf("xhci: config header read failed (%d)\n", n);
        return -1;
    }
    d->config_value = cfg_head[5];
    u32 total = rd16le(cfg_head + 2);
    if (total == 0) {
        total = 64;
    }
    if (total > XHCI_CFG_MAX) {
        printf("xhci: config too large (%u B), truncating parse\n", total);
        total = XHCI_CFG_MAX;
    }
    n = xhci_get_descriptor(d, 2, 0, (u16)total, (u8 *)d->dma_buf);
    if (n <= 0) {
        printf("xhci: config descriptor read failed (%d)\n", n);
        return -1;
    }
    xhci_parse_config(d, (const u8 *)d->dma_buf, (u32)n);

    if (xhci_configure_endpoints(d) != 0) {
        return -1;
    }
    if (xhci_ctrl_nodata(d, 0x00, 9 /* SET_CONFIGURATION */, d->config_value,
                         0) != 0) {
        printf("xhci: Set Configuration failed (slot %u)\n", slot);
        return -1;
    }
    printf("xhci: slot %u configured (value %u)\n", slot, d->config_value);

    if (d->dev_class == 0x09) {
        return xhci_hub_descend(c, index, d, depth);
    }
    if ((d->stor_bulk_in != 0 && d->stor_bulk_out != 0) ||
        (d->stor_uas && d->uas_cmd_ep != 0 && d->uas_status_ep != 0)) {
        (void)xhci_storage_attach(d);
    }
    if (d->hid_ep != 0) {
        (void)xhci_hid_attach(d);
    }
    return 0;
}

static int xhci_enumerate_port(struct xhci_ctrl *c, unsigned index, u32 port) {
    u32 speed = 0;
    if (xhci_port_reset(c, port, &speed) != 0) {
        return -1;
    }
    printf("xhci%u: port %u enabled (%s)\n", index, port,
           xhci_port_speed_name(speed));
    return xhci_enumerate_device(c, index, 0 /* route */, port, 0, 0, 0,
                                 speed, 0 /* depth */);
}

/* ------------------------------------------------------------------ */
/* Hub class driver: port status/reset/power via class requests        */
/* ------------------------------------------------------------------ */

#define XHUB_FEAT_RESET 4u
#define XHUB_FEAT_POWER 8u
#define XPORT_STAT_CONNECTION 0x0001u
#define XPORT_STAT_ENABLE     0x0002u
#define XPORT_STAT_RESET      0x0010u
#define XPORT_STAT_POWER      0x0100u
#define XPORT_STAT_LOW_SPEED  0x0200u
#define XPORT_STAT_HIGH_SPEED 0x0400u

static int xhci_hub_get_status(struct xhci_dev *d, u32 port, u16 *st,
                               u16 *ch) {
    u8 setup[8] = {0xA3, 0x00, 0, 0, (u8)(port & 0xffu), (u8)(port >> 8), 4, 0};
    u32 actual = 0;
    if (xhci_control_xfer(d, setup, d->dma_phys, 4, true, XHCI_POLL_LIMIT,
                          &actual) != 0 ||
        actual < 4) {
        return -1;
    }
    const u8 *buf = (const u8 *)d->dma_buf;
    *st = rd16le(buf);
    *ch = rd16le(buf + 2);
    return 0;
}

static int xhci_hub_set_feature(struct xhci_dev *d, u32 port, u16 feat) {
    u8 setup[8] = {0xA3, 0x03, (u8)(feat & 0xffu), (u8)(feat >> 8),
                   (u8)(port & 0xffu), (u8)(port >> 8), 0, 0};
    return xhci_control_xfer(d, setup, 0, 0, false, XHCI_POLL_LIMIT, 0);
}

static int xhci_hub_port_attach(struct xhci_ctrl *c, unsigned index,
                                struct xhci_dev *hub, u32 port, u32 depth) {
    u16 st = 0, ch = 0;
    if (xhci_hub_get_status(hub, port, &st, &ch) != 0) {
        return -1;
    }
    if ((st & XPORT_STAT_CONNECTION) == 0) {
        return 0;
    }
    if (hub->hub_pps) {
        (void)xhci_hub_set_feature(hub, port, XHUB_FEAT_POWER);
        for (int i = 0; i < 10; i++) {
            if (xhci_hub_get_status(hub, port, &st, &ch) == 0 &&
                (st & XPORT_STAT_POWER) != 0) {
                break;
            }
            timer_sleep_ms(10);
        }
    }
    if (xhci_hub_set_feature(hub, port, XHUB_FEAT_RESET) != 0) {
        printf("xhci: hub slot %u port %u reset request failed\n", hub->slot,
               port);
        return -1;
    }
    bool enabled = false;
    for (int i = 0; i < 200; i++) {
        if (xhci_hub_get_status(hub, port, &st, &ch) != 0) {
            break;
        }
        if ((st & XPORT_STAT_RESET) == 0 && (st & XPORT_STAT_ENABLE) != 0) {
            enabled = true;
            break;
        }
        timer_sleep_ms(10);
    }
    if (!enabled) {
        printf("xhci: hub slot %u port %u did not enable (status 0x%04x)\n",
               hub->slot, port, st);
        return -1;
    }

    u32 speed = (st & XPORT_STAT_LOW_SPEED) != 0   ? XHCI_SPEED_LS
                : (st & XPORT_STAT_HIGH_SPEED) != 0 ? XHCI_SPEED_HS
                                                    : XHCI_SPEED_FS;
    u32 p = port > 15u ? 15u : port;
    /* Route string: port nibble at this hub's depth (root port of the
     * chain is not encoded — matches Linux usb device route rules). */
    u32 route = hub->route | (p << (4u * depth));
    u32 tt_slot = 0, tt_port = 0, tt_think = 0;
    if (hub->speed == XHCI_SPEED_HS &&
        (speed == XHCI_SPEED_FS || speed == XHCI_SPEED_LS)) {
        tt_slot = hub->slot;
        tt_port = port;
        tt_think = hub->hub_think;
    }
    printf("xhci: hub slot %u port %u device (%s, route 0x%x)\n", hub->slot,
           port, xhci_port_speed_name(speed), route);
    return xhci_enumerate_device(c, index, route, 0 /* root port */, tt_slot,
                                 tt_port, tt_think, speed, depth + 1);
}

static int xhci_hub_descend(struct xhci_ctrl *c, unsigned index,
                            struct xhci_dev *hub, u32 depth) {
    if (depth >= 3u) {
        printf("xhci: hub depth limit reached at slot %u\n", hub->slot);
        return 0;
    }
    u8 desc[64];
    int n = xhci_get_descriptor(hub, 0x29 /* HUB */, 0, sizeof(desc), desc);
    if (n < 7) {
        printf("xhci: hub descriptor read failed (%d)\n", n);
        return -1;
    }
    hub->hub_nbr = desc[2];
    u16 chars = rd16le(desc + 3);
    hub->hub_think = (u8)((chars >> 5) & 3u); /* TT think time [6:5] */
    hub->hub_pps = (chars & 3u) == 1u;        /* per-port power mode */
    printf("xhci: hub slot %u: %u ports (think=%u, per-port-power=%d)\n",
           hub->slot, hub->hub_nbr, hub->hub_think, hub->hub_pps ? 1 : 0);
    for (u32 port = 1; port <= hub->hub_nbr; port++) {
        (void)xhci_hub_port_attach(c, index, hub, port, depth);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Controller bring-up + probe                                         */
/* ------------------------------------------------------------------ */

static int xhci_ctrl_init(struct xhci_ctrl *c, struct pci_device *dev) {
    memset(c, 0, sizeof(*c));
    c->dev = dev;
    c->event_cycle = 1;

    u32 bar_lo = pci_config_read32(dev->bus, dev->slot, dev->func, 0x10);
    if ((bar_lo & 1u) != 0) {
        return -1;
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
    pci_disable_interrupts(dev); /* polled event ring */

    uintptr_t mmio = vmm_map_mmio((phys_addr_t)bar_phys, 0x4000);
    if (mmio == 0) {
        return -1;
    }
    c->mmio = (volatile u8 *)mmio;

    u32 cap0 = xhci_read32(c->mmio, XHCI_CAP_LENGTH);
    u32 cap_length = cap0 & 0xffu;
    u32 version = (cap0 >> 16) & 0xffffu;
    u32 hcs1 = xhci_read32(c->mmio, XHCI_HCS_PARAMS1);
    u32 hcs2 = xhci_read32(c->mmio, XHCI_HCS_PARAMS2);
    u32 hcc1 = xhci_read32(c->mmio, XHCI_HCC_PARAMS1);
    u32 db_off = xhci_read32(c->mmio, XHCI_DB_OFF) & ~0x3u;
    u32 rt_off = xhci_read32(c->mmio, XHCI_RT_OFF) & ~0x1fu;

    c->max_slots = hcs1 & 0xffu;
    c->max_ports = (hcs1 >> 24) & 0xffu;
    c->max_scratch = (u32)((((hcs2 >> 21) & 0x1fu) << 5) | ((hcs2 >> 27) & 0x1fu));
    c->ac64 = (hcc1 & (1u << 2)) != 0;
    c->ppc = (hcc1 & (1u << 3)) != 0;
    c->op_base = c->mmio + cap_length;
    c->rt_base = c->mmio + rt_off;
    c->db_base = c->mmio + db_off;

    u32 slots_en = c->max_slots;
    if (slots_en == 0 || slots_en > XHCI_MAX_SLOTS_EN) {
        slots_en = c->max_slots == 0 ? 0 : XHCI_MAX_SLOTS_EN;
    }

    printf("xhci: version %x.%02x, %u slots, %u ports, %u scratchpad buffers, ctx=%uB\n",
           version >> 8, version & 0xffu, c->max_slots, c->max_ports,
           c->max_scratch, c->ac64 ? 64 : 32);

    /* Halt, then reset the controller. */
    if (xhci_wait_status(c, XHCI_USBSTS_CNR, 0) < 0) {
        printf("xhci: controller never became ready\n");
        return -1;
    }
    u32 cmd = xhci_read32(c->op_base, XHCI_OP_USBCMD);
    xhci_write32(c->op_base, XHCI_OP_USBCMD, cmd & ~XHCI_USBCMD_RUN);
    if (xhci_wait_status(c, XHCI_USBSTS_HALTED, XHCI_USBSTS_HALTED) < 0) {
        printf("xhci: controller did not halt\n");
        return -1;
    }
    xhci_write32(c->op_base, XHCI_OP_USBCMD, XHCI_USBCMD_RESET);
    for (u32 spun = 0; spun < XHCI_POLL_LIMIT; spun++) {
        if ((xhci_read32(c->op_base, XHCI_OP_USBCMD) & XHCI_USBCMD_RESET) == 0) {
            break;
        }
        go_cpu_relax();
    }
    if (xhci_wait_status(c, XHCI_USBSTS_CNR, 0) < 0) {
        printf("xhci: reset did not complete\n");
        return -1;
    }

    /* DCBAA (zeroed; per-slot entries published at Address Device)
     * and scratchpad buffers. */
    c->dcbaa_virt = xhci_alloc_page(&c->dcbaa_phys);
    c->event_ring = (struct xhci_trb *)xhci_alloc_page(&c->event_ring_phys);
    c->erst = (struct xhci_erst_entry *)xhci_alloc_page(&c->erst_phys);
    if (xhci_ring_init(&c->cmd_ring, XHCI_CMD_RING_TRBS) != 0) {
        printf("xhci: command ring allocation failed\n");
        return -1;
    }
    if (!c->dcbaa_virt || !c->event_ring || !c->erst) {
        printf("xhci: ring/DCBAA allocation failed\n");
        return -1;
    }

    if (c->max_scratch != 0) {
        u32 nscratch = c->max_scratch;
        if (nscratch > 64) {
            nscratch = 64;
        }
        c->scratch_virt = xhci_alloc_page(&c->scratch_phys);
        if (c->scratch_virt == 0) {
            return -1;
        }
        volatile u32 *arr = (volatile u32 *)c->scratch_virt;
        for (u32 i = 0; i < nscratch; i++) {
            uintptr_t phys = 0;
            void *page = xhci_alloc_page(&phys);
            if (page == 0) {
                return -1;
            }
            arr[i * 2] = (u32)(phys & 0xffffffffu);
            arr[i * 2 + 1] = (u32)((u64)phys >> 32);
        }
        volatile u32 *dcbaa = (volatile u32 *)c->dcbaa_virt;
        dcbaa[0] = (u32)(c->scratch_phys & 0xffffffffu);
        dcbaa[1] = (u32)((u64)c->scratch_phys >> 32);
    }

    /* Event ring segment table (one segment, producer cycle = 1). */
    c->erst[0].base_lo = (u32)(c->event_ring_phys & 0xffffffffu);
    c->erst[0].base_hi = (u32)((u64)c->event_ring_phys >> 32);
    c->erst[0].reserved = 0;
    c->erst[0].control = 1;

    xhci_write32(c->op_base, XHCI_OP_CONFIG, slots_en);
    xhci_write32(c->op_base, XHCI_OP_DCBAAP_HI, (u32)((u64)c->dcbaa_phys >> 32));
    xhci_write32(c->op_base, XHCI_OP_DCBAAP_LO, (u32)(c->dcbaa_phys & 0xffffffffu));

    xhci_write32(c->rt_base, XHCI_RT_ERSTSZ, 1);
    xhci_write32(c->rt_base, XHCI_RT_ERSTBA_HI, (u32)((u64)c->erst_phys >> 32));
    xhci_write32(c->rt_base, XHCI_RT_ERSTBA_LO, (u32)(c->erst_phys & 0xffffffffu));
    xhci_write32(c->rt_base, XHCI_RT_ERDP_HI, (u32)((u64)c->event_ring_phys >> 32));
    xhci_write32(c->rt_base, XHCI_RT_ERDP_LO,
                 (u32)(c->event_ring_phys & 0xffffffffu) | (1u << 3));
    /* Interrupter 0: clear pending, interrupts stay disabled until
     * xhci_after_sched_init() enables MSI-X/MSI (enumeration polls). */
    sem_init(&c->evt_sem, 0);
    xhci_write32(c->rt_base, XHCI_RT_IMAN, 1u);

    xhci_write32(c->op_base, XHCI_OP_CRCR_HI, (u32)((u64)c->cmd_ring.phys >> 32));
    xhci_write32(c->op_base, XHCI_OP_CRCR_LO,
                 (u32)(c->cmd_ring.phys & 0xffffffffu) | 1u); /* RCS = 1 */

    /* Run the controller. */
    xhci_write32(c->op_base, XHCI_OP_USBCMD, XHCI_USBCMD_RUN);
    if (xhci_wait_status(c, XHCI_USBSTS_CNR, 0) < 0 ||
        xhci_wait_status(c, XHCI_USBSTS_HALTED, 0) < 0) {
        printf("xhci: controller did not start\n");
        return -1;
    }
    printf("xhci: controller running\n");
    return 0;
}

static int xhci_probe(struct pci_device *dev) {
    if (xhci_ctrl_count >= XHCI_MAX_CTRLS) {
        return -1;
    }
    struct xhci_ctrl *c = &xhci_ctrls[xhci_ctrl_count];
    if (xhci_ctrl_init(c, dev) < 0) {
        memset(c, 0, sizeof(*c));
        return -1;
    }
    c->used = true;
    xhci_ctrl_count++;
    unsigned index = xhci_ctrl_count - 1;

    for (u32 port = 1; port <= c->max_ports; port++) {
        volatile u8 *reg = c->op_base + XHCI_OP_PORT_BASE + (port - 1) * 8;
        u32 v = xhci_read32(reg, 0);
        if ((v & XHCI_PORT_CONNECT) == 0) {
            continue;
        }
        printf("xhci%u: device on port %u (LINK=0x%x)\n", index, port,
               (v >> 5) & 0xfu);
        (void)xhci_enumerate_port(c, index, port);
    }
    return 0;
}

static struct pci_driver xhci_driver = {
    .name = "xhci",
    .class_mask = 0xffffffu,
    .class_value = (0x0cu << 16) | (0x03u << 8) | 0x30u,
    .probe = xhci_probe,
};

void xhci_driver_init(void) {
    pci_register_driver(&xhci_driver);
}
