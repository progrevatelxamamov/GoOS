/*
 * virtio-input (spec 5.8) keyboard driver.
 *
 * Queue 0 (eventq) delivers struct {u16 type, u16 code, u32 value}
 * events pre-posted in a small buffer pool; queue 1 (statusq) is
 * initialized but never posted to (no LED control).  EV_KEY events
 * are translated (Linux input codes) into the console stdin queue
 * via ps2kbd_push_char(), so PS/2, USB HID and virtio keyboards all
 * type into the same place.  Shift state (either Shift key) selects
 * the shifted glyphs.
 *
 * Configuration reads (select/subsels) follow uapi virtio_input.h:
 * DEVIDS (3) for bustype/vendor/product/version, ID_NAME (1) for a
 * printable name.  Feature negotiation is VERSION_1 only — the uapi
 * header defines no per-event-type feature bits.
 */

#include <drivers/virtio_input.h>
#include <drivers/virtio.h>
#include <drivers/ps2kbd.h>
#include <pci.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <string.h>
#include <stdio.h>
#include <sched.h>

#include <mm/pmm.h>
#include <mm/vmm.h>

#define VINPUT_MAX_DEVS 2
#define VINPUT_NUM_BUFS 64
#define VINPUT_STATUSQ_DESCS 64u

#define VINPUT_EV_SYN 0x00u
#define VINPUT_EV_KEY 0x01u

#define VINPUT_CFG_ID_NAME   1u
#define VINPUT_CFG_ID_SERIAL 2u
#define VINPUT_CFG_ID_DEVIDS 3u

struct virtio_input_event {
    u16 type;
    u16 code;
    u32 value;
} GOPACKED;

struct vinput_dev {
    struct virtio_dev vd;
    void *bufs; /* NUM_BUFS ring of events */
    uintptr_t bufs_phys;
    s16 buf_of_desc[VINPUT_NUM_BUFS];
    bool shift;
    bool used;
    unsigned index;
};

static struct vinput_dev vinput_devs[VINPUT_MAX_DEVS];
static u32 vinput_count;

/* Linux input code -> ASCII, honoring the shift state.  Pure (host-
 * tested).  Returns 0 for unmapped keys. */
static char vinput_key_char(u16 code, bool shift) {
    if (code >= 16u && code <= 25u) { /* Q..P */
        char c = "qwertyuiop"[code - 16u];
        return shift ? (char)(c - 'a' + 'A') : c;
    }
    if (code >= 30u && code <= 38u) { /* A..L */
        char c = "asdfghjkl"[code - 30u];
        return shift ? (char)(c - 'a' + 'A') : c;
    }
    if (code >= 44u && code <= 50u) { /* Z..M */
        char c = "zxcvbnm"[code - 44u];
        return shift ? (char)(c - 'a' + 'A') : c;
    }
    switch (code) {
    case 2:  return shift ? '!' : '1';
    case 3:  return shift ? '@' : '2';
    case 4:  return shift ? '#' : '3';
    case 5:  return shift ? '$' : '4';
    case 6:  return shift ? '%' : '5';
    case 7:  return shift ? '^' : '6';
    case 8:  return shift ? '&' : '7';
    case 9:  return shift ? '*' : '8';
    case 10: return shift ? '(' : '9';
    case 11: return shift ? ')' : '0';
    case 12: return shift ? '_' : '-';
    case 13: return shift ? '+' : '=';
    case 14: return '\b';
    case 28: return '\n';
    case 39: return shift ? ':' : ';';
    case 40: return shift ? '"' : '\'';
    case 41: return shift ? '~' : '`';
    case 43: return shift ? '|' : '\\';
    case 51: return shift ? '<' : ',';
    case 52: return shift ? '>' : '.';
    case 53: return shift ? '?' : '/';
    case 57: return ' ';
    default: return 0;
    }
}

static void vinput_handle_event(struct vinput_dev *d,
                                const struct virtio_input_event *ev) {
    if (ev->type != VINPUT_EV_KEY) {
        return;
    }
    if (ev->code == 42u || ev->code == 54u) { /* KEY_LEFT/RIGHTSHIFT */
        d->shift = ev->value != 0;
        return;
    }
    if (ev->value == 0) {
        return; /* key release */
    }
    char c = vinput_key_char(ev->code, d->shift);
    if (c != 0) {
        ps2kbd_push_char(c);
    }
}

static void vinput_post(struct vinput_dev *d, u16 buf_idx) {
    struct vring *vq = &d->vd.vrings[0];
    u16 desc = vring_alloc_desc(vq);
    if (desc == 0xffffu) {
        return;
    }
    d->buf_of_desc[desc] = (s16)buf_idx;
    vq->desc[desc].addr =
        (u64)(d->bufs_phys + (uintptr_t)buf_idx * sizeof(struct virtio_input_event));
    vq->desc[desc].len = sizeof(struct virtio_input_event);
    vq->desc[desc].flags = VRING_DESC_F_WRITE;
    vq->desc[desc].next = 0;
    fence();
    vring_push(&d->vd, 0, vq, desc);
}

static void vinput_thread(void *arg) {
    struct vinput_dev *d = (struct vinput_dev *)arg;
    struct vring *vq = &d->vd.vrings[0];
    for (;;) {
        bool any = false;
        u32 id = 0;
        u32 len = 0;
        while (vring_poll_used(vq, &id, &len)) {
            any = true;
            if (id < VINPUT_NUM_BUFS && d->buf_of_desc[id] >= 0) {
                u16 bidx = (u16)d->buf_of_desc[id];
                struct virtio_input_event ev;
                memcpy(&ev,
                       (const u8 *)d->bufs +
                           (size_t)bidx * sizeof(struct virtio_input_event),
                       sizeof(ev));
                vring_free_chain(vq, (u16)id);
                d->buf_of_desc[id] = -1;
                vinput_post(d, bidx);
                vinput_handle_event(d, &ev);
            }
        }
        if (!any) {
            (void)virtio_wait_step(&d->vd, 0);
        }
    }
}

static int vinput_probe(struct pci_device *dev) {
    if (dev->device != 0x1052 && dev->device != 0x1011) {
        return -1; /* not virtio-input (modern 0x1052 / legacy 0x1011) */
    }
    if (vinput_count >= VINPUT_MAX_DEVS) {
        return -1;
    }
    struct vinput_dev *d = &vinput_devs[vinput_count];
    memset(d, 0, sizeof(*d));
    d->index = vinput_count;

    if (virtio_dev_init(&d->vd, dev, VIRTIO_F_VERSION_1) != 0) {
        return -1;
    }
    if (vring_init(&d->vd, 0, VINPUT_NUM_BUFS) != 0) {
        return -1;
    }
    if (vring_init(&d->vd, 1, VINPUT_STATUSQ_DESCS) != 0) {
        printf("virtio-input: no status queue (continuing)\n");
    }

    uintptr_t phys = pmm_alloc_contig(1, 1);
    if (phys == 0) {
        return -1;
    }
    memset((void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys), 0,
           PAGE_SIZE_4K);
    d->bufs_phys = phys;
    d->bufs = (void *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)phys);
    for (u32 i = 0; i < VINPUT_NUM_BUFS; i++) {
        d->buf_of_desc[i] = -1;
    }
    for (u32 i = 0; i < VINPUT_NUM_BUFS; i++) {
        vinput_post(d, (u16)i);
    }

    /* Identify the device for the boot log. */
    virtio_config_write8(&d->vd, 0, VINPUT_CFG_ID_DEVIDS);
    virtio_config_write8(&d->vd, 1, 0);
    u16 bustype = virtio_config_read16(&d->vd, 8);
    u16 vendor = virtio_config_read16(&d->vd, 10);
    u16 product = virtio_config_read16(&d->vd, 12);
    u16 version = virtio_config_read16(&d->vd, 14);
    virtio_config_write8(&d->vd, 0, VINPUT_CFG_ID_NAME);
    virtio_config_write8(&d->vd, 1, 0);
    virtio_config_write8(&d->vd, 2, 128);
    char name[129];
    u32 nlen = 0;
    for (; nlen < 128; nlen++) {
        char ch = (char)virtio_config_read8(&d->vd, 8u + nlen);
        name[nlen] = ch;
        if (ch == 0) {
            break;
        }
    }
    name[128] = 0;
    printf("virtio-input: '%s' bustype=%u vid=%04x pid=%04x ver=%u\n",
           name, bustype, vendor, product, version);

    virtio_dev_start(&d->vd);
    d->used = true;
    vinput_count++;
    printf("virtio-input: keyboard %u ready\n", d->index);
    return 0;
}

static struct pci_driver vinput_driver = {
    .name = "virtio-input",
    .vendor = 0x1af4,
    .device = 0, /* wildcard: probe validates 0x1052/0x1011 */
    .probe = vinput_probe,
};

void virtio_input_driver_init(void) {
    pci_register_driver(&vinput_driver);
}

void virtio_input_after_sched_init(void) {
    for (u32 i = 0; i < VINPUT_MAX_DEVS; i++) {
        if (vinput_devs[i].used) {
            thread_create("vinput", vinput_thread, &vinput_devs[i],
                          KSTACK_SIZE, true);
        }
    }
}
