/*
 * USB xHCI host controller driver — bring-up scaffold.
 *
 * What works:
 *   - PCI discovery (class 0x0c subclass 0x03 prog-if 0x30), BAR0 MMIO
 *   - capability decoding, controller halt + reset, CNR waits
 *   - DCBAAP with per-slot device contexts and scratchpad buffers
 *   - command ring with Link TRB, event ring behind a 1-segment ERST,
 *     polled completions (interrupts stay off)
 *   - controller start, per-port power/reset handling, and an
 *     Enable Slot command for the first reset-enabled device
 *
 * What is deliberately not here yet: Address Device / Configure
 * Endpoint and EP0 transfer rings (descriptor reads), endpoint
 * rings, interrupt-driven event handling, and any class drivers
 * (HID, mass storage).  That is the next step on top of these rings.
 *
 * Register bit layouts follow the xHCI 1.2 spec (see also Linux's
 * xhci.h/xhci-caps.h/xhci-port.h, which this file mirrors).
 */

#include <drivers/xhci.h>
#include <pci.h>
#include <compiler.h>
#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>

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
#define XHCI_RT_ERSTSZ    0x28
#define XHCI_RT_ERSTBA_LO 0x30
#define XHCI_RT_ERSTBA_HI 0x34
#define XHCI_RT_ERDP_LO   0x38
#define XHCI_RT_ERDP_HI   0x3c

/* PORTSC bits. */
#define XHCI_PORT_CONNECT (1u << 0)
#define XHCI_PORT_PE      (1u << 1)
#define XHCI_PORT_RESET   (1u << 4)
#define XHCI_PORT_PLS_MASK (0xfu << 5)
#define XHCI_PORT_POWER   (1u << 9)
#define XHCI_PORT_SPEED_MASK (0xfu << 10)
#define XHCI_PORT_LINK_STROBE (1u << 16)
#define XHCI_PORT_CHANGE_MASK ((1u << 17) | (1u << 18) | (1u << 19) | \
                               (1u << 20) | (1u << 21) | (1u << 22) | (1u << 23))
#define XHCI_PORT_WR      (1u << 31)

/* TRB types. */
#define XHCI_TRB_LINK          6
#define XHCI_TRB_ENABLE_SLOT   1
#define XHCI_TRB_CMD_COMPLETE  33

#define XHCI_CMD_RING_TRBS   64
#define XHCI_EVENT_RING_TRBS 64
#define XHCI_MAX_CTRLS       2
#define XHCI_MAX_SLOTS_EN    64u
#define XHCI_POLL_LIMIT      50000000u

struct xhci_trb {
    u32 dw[4];
} GOPACKED;

struct xhci_erst_entry {
    u32 base_lo;
    u32 base_hi;
    u32 reserved;
    u32 control; /* bit 0: producer cycle state */
} GOPACKED;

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
    void *devctx_virt;
    uintptr_t devctx_phys;
    u32 devctx_size;
    void *scratch_virt;
    uintptr_t scratch_phys;

    struct xhci_trb *cmd_ring;
    uintptr_t cmd_ring_phys;
    u32 cmd_prod;
    u32 cmd_cycle;

    struct xhci_trb *event_ring;
    uintptr_t event_ring_phys;
    struct xhci_erst_entry *erst;
    uintptr_t erst_phys;
    u32 event_consumer;
    u32 event_cycle;

    bool used;
    int enabled_port;
    u32 enabled_slot;
};

static struct xhci_ctrl xhci_ctrls[XHCI_MAX_CTRLS];
static u32 xhci_ctrl_count;

static u32 xhci_read32(volatile u8 *base, u32 off) {
    return *(volatile u32 *)(base + off);
}

static void xhci_write32(volatile u8 *base, u32 off, u32 val) {
    *(volatile u32 *)(base + off) = val;
}

static void *xhci_alloc_page(uintptr_t *phys_out) {
    uintptr_t phys = pmm_alloc_contig(1, 1);
    if (phys == 0) {
        return 0;
    }
    void *virt = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    memset(virt, 0, PAGE_SIZE_4K);
    *phys_out = phys;
    return virt;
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

/* Issue one command-ring TRB and poll the event ring for its
 * completion event.  Returns the completion code (1 = success) or -1
 * on timeout.  When slot_out is non-NULL it receives the slot ID from
 * the completion event. */
static int xhci_command(struct xhci_ctrl *c, u32 type, u64 ptr,
                        u32 slot_id, u32 *slot_out) {
    if (c->cmd_prod >= XHCI_CMD_RING_TRBS - 1) {
        c->cmd_prod = 0;
        c->cmd_cycle ^= 1;
    }
    u32 idx = c->cmd_prod;
    struct xhci_trb *trb = &c->cmd_ring[idx];
    memset(trb, 0, sizeof(*trb));
    trb->dw[0] = (u32)(ptr & 0xffffffffu);
    trb->dw[1] = (u32)(ptr >> 32);
    trb->dw[2] = 0;
    trb->dw[3] = c->cmd_cycle | (type << 10) | (slot_id << 24);
    go_compiler_barrier();
    fence();
    c->cmd_prod++;

    u64 expected = (u64)c->cmd_ring_phys + (u64)idx * sizeof(struct xhci_trb);
    /* Ring doorbell 0. */
    xhci_write32(c->db_base, 0, 0);

    for (u32 spun = 0; spun < XHCI_POLL_LIMIT; spun++) {
        volatile u32 *dw = (volatile u32 *)((u8 *)c->event_ring +
                                     c->event_consumer * sizeof(struct xhci_trb));
        u32 dw3 = dw[3];
        if ((dw3 & 1u) != c->event_cycle) {
            go_cpu_relax();
            continue;
        }
        u32 dw0 = dw[0];
        u32 dw1 = dw[1];
        u32 dw2 = dw[2];
        u32 ev_type = (dw3 >> 10) & 0x3fu;
        u32 ev_slot = (dw3 >> 24) & 0xffu;
        xhci_event_consumed(c);
        if (ev_type != XHCI_TRB_CMD_COMPLETE) {
            continue; /* port-status-change and friends: not ours */
        }
        u64 cmd_ptr = (u64)dw0 | ((u64)dw1 << 32);
        if (cmd_ptr != expected) {
            continue;
        }
        if (slot_out != 0) {
            *slot_out = ev_slot;
        }
        return (int)((dw2 >> 24) & 0xffu);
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

/* Power + reset one port.  Returns 0 once the port reports enabled. */
static int xhci_port_reset(struct xhci_ctrl *c, u32 port) {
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
    u32 speed = (v >> 10) & 0xfu;
    printf("xhci: port %u enabled (%s)\n", port, xhci_port_speed_name(speed));
    return 0;
}

static int xhci_ctrl_init(struct xhci_ctrl *c, struct pci_device *dev) {
    memset(c, 0, sizeof(*c));
    c->dev = dev;
    c->enabled_port = -1;
    c->cmd_cycle = 1;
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

    /* DCBAA + device contexts + scratchpad buffers. */
    c->dcbaa_virt = xhci_alloc_page(&c->dcbaa_phys);
    c->devctx_size = c->ac64 ? 64 : 32;
    c->devctx_virt = xhci_alloc_page(&c->devctx_phys);
    c->cmd_ring = (struct xhci_trb *)xhci_alloc_page(&c->cmd_ring_phys);
    c->event_ring = (struct xhci_trb *)xhci_alloc_page(&c->event_ring_phys);
    c->erst = (struct xhci_erst_entry *)xhci_alloc_page(&c->erst_phys);
    if (!c->dcbaa_virt || !c->devctx_virt || !c->cmd_ring ||
        !c->event_ring || !c->erst) {
        printf("xhci: ring/DCBAA allocation failed\n");
        return -1;
    }

    volatile u32 *dcbaa = (volatile u32 *)c->dcbaa_virt;
    for (u32 i = 1; i <= slots_en; i++) {
        u64 ctx = (u64)c->devctx_phys + (u64)(i - 1) * c->devctx_size;
        dcbaa[i * 2] = (u32)(ctx & 0xffffffffu);
        dcbaa[i * 2 + 1] = (u32)(ctx >> 32);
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
        dcbaa[0] = (u32)(c->scratch_phys & 0xffffffffu);
        dcbaa[1] = (u32)((u64)c->scratch_phys >> 32);
    }

    /* Command ring: usable TRBs 0..62, Link TRB at 63 (toggle cycle). */
    struct xhci_trb *link = &c->cmd_ring[XHCI_CMD_RING_TRBS - 1];
    link->dw[0] = (u32)(c->cmd_ring_phys & 0xffffffffu);
    link->dw[1] = (u32)((u64)c->cmd_ring_phys >> 32);
    link->dw[2] = 0;
    link->dw[3] = 1u | (1u << 1) | (XHCI_TRB_LINK << 10);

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
    /* Interrupter 0: clear pending, keep interrupts disabled (polled). */
    xhci_write32(c->rt_base, XHCI_RT_IMAN, 1u);

    xhci_write32(c->op_base, XHCI_OP_CRCR_HI, (u32)((u64)c->cmd_ring_phys >> 32));
    xhci_write32(c->op_base, XHCI_OP_CRCR_LO,
                 (u32)(c->cmd_ring_phys & 0xffffffffu) | 1u); /* RCS = 1 */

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

    /* Reset the first connected port and allocate it a slot.  Full
     * enumeration (Address Device, descriptors, class drivers) is the
     * next step; this already proves the command/event rings end to end. */
    for (u32 port = 1; port <= c->max_ports; port++) {
        volatile u8 *reg = c->op_base + XHCI_OP_PORT_BASE + (port - 1) * 8;
        u32 v = xhci_read32(reg, 0);
        if ((v & XHCI_PORT_CONNECT) == 0) {
            continue;
        }
        printf("xhci%u: device on port %u (LINK=0x%x)\n", index, port,
               (v & XHCI_PORT_PLS_MASK) >> 5);
        if (xhci_port_reset(c, port) < 0) {
            continue;
        }
        u32 slot = 0;
        int code = xhci_command(c, XHCI_TRB_ENABLE_SLOT, 0, 0, &slot);
        if (code != 1) {
            printf("xhci: Enable Slot completion code %d\n", code);
            break;
        }
        c->enabled_port = (int)port;
        c->enabled_slot = slot;
        printf("xhci: slot %u enabled for port %u\n", slot, port);
        break;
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
