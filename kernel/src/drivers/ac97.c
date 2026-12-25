/*
 * Intel ICH AC'97 audio driver (PCM-out playback only).
 *
 *   - BAR0: Native Audio Mixer (NAM) — codec registers, 16-bit I/O
 *     at base+reg (primary codec at offset 0)
 *   - BAR1: Native Audio Bus Mastering (NABM) — PCM-out block at
 *     +0x10 (BDBAR/CIV/LVI/SR/PICB/PIV/CR), global control/status at
 *     +0x2C/+0x30, codec access semaphore at +0x34
 *   - playback: 32-entry buffer-descriptor ring; each BD points at a
 *     pool buffer of stereo s16 frames, length in 16-bit samples,
 *     IOC bit raises a completion interrupt per buffer
 *
 * ac97_play() programs a batch of buffers, starts the busmaster,
 * and waits for LVBCI/DCH in the status register — via the done
 * semaphore once the scheduler is up (with a timed re-poll, so a
 * misrouted INTx only costs wakeup latency), by spinning before.
 * The codec link runs at the AC'97 default 48 kHz; the rate is
 * programmed explicitly when the codec reports variable-rate
 * support (VRA).  Recording (PCM-in/mic) is not implemented.
 *
 * Register offsets and bit meanings follow Intel's ICH datasheet
 * as implemented by Linux sound/pci/intel8x0.c; BD-ring semantics
 * (32 entries, length in samples, IOC/BUP flags) cross-checked
 * against QEMU's hw/audio/ac97.c.
 */

#include <drivers/ac97.h>
#include <pci.h>
#include <compiler.h>
#include <arch.h>
#include <arch/x86/cpu.h>
#include <arch/x86/interrupt.h>
#include <arch/x86/ioapic.h>
#include <arch/x86/timer.h>
#include <sched.h>
#include <string.h>
#include <stdio.h>

#include <mm/pmm.h>
#include <mm/vmm.h>

/* NAM codec registers (16-bit, at BAR0 + reg). */
#define AC97_REG_RESET        0x00u
#define AC97_REG_MASTER       0x02u
#define AC97_REG_HEADPHONE    0x04u
#define AC97_REG_PCM_OUT      0x08u
#define AC97_REG_EXT_STATUS   0x28u
#define AC97_REG_FRONT_DAC_RATE 0x2au
#define AC97_REG_VENDOR1      0x7cu
#define AC97_REG_VENDOR2      0x7eu
#define AC97_EXT_VRA          0x0001u /* variable rate audio capable */

/* NABM registers (BAR1 + offset). */
#define AC97_PO_BDBAR  0x10u /* dword: BD list base address */
#define AC97_PO_CIV    0x14u /* byte:  current index value (RO) */
#define AC97_PO_LVI    0x15u /* byte:  last valid index */
#define AC97_PO_SR     0x16u /* byte:  status */
#define AC97_PO_PICB   0x18u /* word:  position in current buffer (RO) */
#define AC97_PO_PIV    0x1au /* byte:  prefetched index value (RO) */
#define AC97_PO_CR     0x1bu /* byte:  control */
#define AC97_REG_GLOB_CNT 0x2cu /* dword */
#define AC97_REG_GLOB_STA 0x30u /* dword */
#define AC97_REG_ACC_SEMA 0x34u /* byte: codec access semaphore */

#define AC97_GLOB_COLD 0x02u /* cold reset */
#define AC97_GLOB_WARM 0x04u /* warm reset */
#define AC97_GLOB_STA_PCR 0x100u /* primary codec ready */

#define AC97_SR_DCH   0x01u /* DMA controller halted */
#define AC97_SR_CELV  0x02u /* current equals last valid */
#define AC97_SR_LVBCI 0x04u /* last valid buffer completion interrupt */
#define AC97_SR_BCIS  0x08u /* buffer completion interrupt status */
#define AC97_SR_FIFOE 0x10u /* FIFO error */
#define AC97_SR_CLEAR_MASK (AC97_SR_BCIS | AC97_SR_LVBCI | AC97_SR_FIFOE)

#define AC97_CR_START      0x01u /* start busmaster */
#define AC97_CR_RESETREGS  0x02u /* reset busmaster registers */
#define AC97_CR_LVBIE      0x04u /* last valid buffer interrupt enable */
#define AC97_CR_FEIE       0x08u /* FIFO error interrupt enable */
#define AC97_CR_IOCE       0x10u /* interrupt on completion enable */

#define AC97_BD_COUNT    32u   /* hardware ring size */
#define AC97_POOL_BUFS   16u   /* buffers per batch */
#define AC97_BUF_FRAMES  1024u /* stereo frames per buffer */
#define AC97_BUF_BYTES   (AC97_BUF_FRAMES * 2u * sizeof(s16))
#define AC97_SAMPLE_RATE 48000u
#define AC97_SPIN_LIMIT  2000000u

struct ac97_bd {
    u32 addr;
    u16 len; /* buffer length in 16-bit samples */
    u16 ctl; /* bit15: IOC (interrupt on completion); bit14: BUP */
} GOPACKED;

struct ac97_dev {
    struct pci_device *pci;
    u16 nam;   /* BAR0 I/O base */
    u16 nabm;  /* BAR1 I/O base */
    struct ac97_bd *bds;
    uintptr_t bds_phys;
    u8 *pool; /* AC97_POOL_BUFS buffers of AC97_BUF_BYTES */
    uintptr_t pool_phys;
    struct semaphore op_sem;   /* serialize ac97_play() calls */
    struct semaphore done_sem; /* posted by the completion ISR */
    bool irqs_on;
    bool used;
};

static struct ac97_dev ac97;

/* Pure packing helpers (host-tested).  Volume word: 0 = loudest,
 * 31 = -31.5 dB, bit 15 = mute (per channel fields 5:0 / 13:8). */
static u16 ac97_volume_word(u32 left, u32 right, bool mute) {
    return (u16)((mute ? 0x8000u : 0u) | ((right & 0x1fu) << 8) |
                 (left & 0x1fu));
}

static void ac97_bd_pack(struct ac97_bd *bd, u32 addr, u16 samples,
                         bool ioc) {
    bd->addr = addr;
    bd->len = samples;
    bd->ctl = ioc ? 0x8000u : 0u; /* IOC; BUP=0: silence on underrun */
}

/* Codec register access is arbitrated by the ACC_SEMA semaphore in
 * the NABM: wait for it to read free, then touch the register (the
 * controller sets it during the access itself).  Best-effort with a
 * bounded wait — the emulated codec releases it instantly. */
static void ac97_codec_begin(struct ac97_dev *d) {
    for (u32 i = 0; i < AC97_SPIN_LIMIT; i++) {
        if ((inb(d->nabm + AC97_REG_ACC_SEMA) & 1u) == 0) {
            return;
        }
        go_cpu_relax();
    }
}

static u16 ac97_codec_read(struct ac97_dev *d, u8 reg) {
    ac97_codec_begin(d);
    return inw(d->nam + reg);
}

static void ac97_codec_write(struct ac97_dev *d, u8 reg, u16 val) {
    ac97_codec_begin(d);
    outw(d->nam + reg, val);
}

static int ac97_wait_codec_ready(struct ac97_dev *d) {
    for (u32 i = 0; i < AC97_SPIN_LIMIT; i++) {
        if ((inl(d->nabm + AC97_REG_GLOB_STA) & AC97_GLOB_STA_PCR) != 0) {
            return 0;
        }
        go_cpu_relax();
    }
    return -1;
}

static void ac97_irq_handler(u32 irq, struct interrupt_frame *frame,
                             void *arg) {
    (void)irq;
    (void)frame;
    struct ac97_dev *d = (struct ac97_dev *)arg;
    u8 sr = inb(d->nabm + AC97_PO_SR);
    if ((sr & AC97_SR_CLEAR_MASK) != 0) {
        outb(d->nabm + AC97_PO_SR, (u8)(sr & AC97_SR_CLEAR_MASK)); /* W1C */
        if (sched_ready()) {
            sem_up(&d->done_sem);
        }
    }
}

/* Wait for LVBCI/DCH: the batch has been played (or the DMA halted
 * at the last valid buffer).  Deadline-bounded at 2 s per batch;
 * batches hold at most ~0.34 s of audio. */
static int ac97_wait_done(struct ac97_dev *d) {
    u64 deadline = timer_monotonic_ns() + 2000000000ull;
    for (;;) {
        u8 sr = inb(d->nabm + AC97_PO_SR);
        if ((sr & (AC97_SR_LVBCI | AC97_SR_DCH)) != 0) {
            return 0;
        }
        if (timer_monotonic_ns() >= deadline) {
            return -1;
        }
        if (d->irqs_on && sched_ready()) {
            (void)sem_down_timeout(&d->done_sem, 2);
        } else {
            go_cpu_relax();
        }
    }
}

static int ac97_run_batch(struct ac97_dev *d, u32 nbufs) {
    outb(d->nabm + AC97_PO_CR, AC97_CR_RESETREGS);
    outb(d->nabm + AC97_PO_SR, AC97_SR_CLEAR_MASK);
    outl(d->nabm + AC97_PO_BDBAR, (u32)d->bds_phys);
    outb(d->nabm + AC97_PO_LVI, (u8)(nbufs - 1));
    go_compiler_barrier();
    fence();
    outb(d->nabm + AC97_PO_CR, AC97_CR_START | AC97_CR_IOCE | AC97_CR_LVBIE);
    int rc = ac97_wait_done(d);
    outb(d->nabm + AC97_PO_CR, 0);
    outb(d->nabm + AC97_PO_SR, AC97_SR_CLEAR_MASK);
    return rc;
}

bool ac97_present(void) {
    return ac97.used;
}

int ac97_play(const s16 *pcm, u32 frames, u32 channels) {
    struct ac97_dev *d = &ac97;
    if (!d->used || pcm == 0 || frames == 0) {
        return -1;
    }
    if (channels != 1 && channels != 2) {
        return -1;
    }
    bool locked = sched_ready();
    if (locked) {
        sem_down(&d->op_sem);
    }
    int rc = 0;
    const s16 *src = pcm;
    u32 remaining = frames;
    while (remaining > 0 && rc == 0) {
        u32 batch = remaining;
        u32 batch_max = AC97_POOL_BUFS * AC97_BUF_FRAMES;
        if (batch > batch_max) {
            batch = batch_max;
        }
        u32 nbufs = 0;
        u32 left = batch;
        while (left > 0) {
            u32 n = left < AC97_BUF_FRAMES ? left : AC97_BUF_FRAMES;
            s16 *dst = (s16 *)(d->pool + nbufs * AC97_BUF_BYTES);
            if (channels == 2) {
                memcpy(dst, src, (size_t)n * 2u * sizeof(s16));
            } else {
                for (u32 i = 0; i < n; i++) {
                    dst[2 * i] = src[i];
                    dst[2 * i + 1] = src[i];
                }
            }
            ac97_bd_pack(&d->bds[nbufs],
                         (u32)(d->pool_phys + nbufs * AC97_BUF_BYTES),
                         (u16)(n * 2u), true);
            src += (size_t)n * channels;
            left -= n;
            nbufs++;
        }
        go_compiler_barrier();
        fence();
        rc = ac97_run_batch(d, nbufs);
        remaining -= batch;
    }
    if (locked) {
        sem_up(&d->op_sem);
    }
    return rc;
}

int ac97_set_volume(u32 left, u32 right) {
    struct ac97_dev *d = &ac97;
    if (!d->used) {
        return -1;
    }
    bool locked = sched_ready();
    if (locked) {
        sem_down(&d->op_sem);
    }
    u16 w = ac97_volume_word(left, right, false);
    ac97_codec_write(d, AC97_REG_MASTER, w);
    ac97_codec_write(d, AC97_REG_PCM_OUT, w);
    ac97_codec_write(d, AC97_REG_HEADPHONE, w);
    if (locked) {
        sem_up(&d->op_sem);
    }
    return 0;
}

/* Short enveloped 880 Hz blip proving the playback path end to end.
 * Integer-only synthesis (ia32 is -msoft-float): a 64-entry sine
 * table driven by a 16.16 fixed-point phase accumulator. */
static const s16 ac97_sine64[64] = {
    0, 1176, 2341, 3483, 4592, 5657, 6667, 7613, 8485, 9276, 9978, 10583,
    11087, 11483, 11769, 11942, 12000, 11942, 11769, 11483, 11087, 10583,
    9978, 9276, 8485, 7613, 6667, 5657, 4592, 3483, 2341, 1176,
    0, -1176, -2341, -3483, -4592, -5657, -6667, -7613, -8485, -9276,
    -9978, -10583, -11087, -11483, -11769, -11942, -12000, -11942, -11769,
    -11483, -11087, -10583, -9978, -9276, -8485, -7613, -6667, -5657,
    -4592, -3483, -2341, -1176
};

static void ac97_blip_thread(void *arg) {
    (void)arg;
    static s16 blip[4800 * 2]; /* 100 ms stereo */
    if (!ac97.used) {
        return;
    }
    /* 880 Hz: step = 880 * 64 * 65536 / 48000 = 76895 (16.16). */
    const u32 step = 76895u;
    u32 phase = 0;
    for (u32 i = 0; i < 4800; i++) {
        s32 v = ac97_sine64[(phase >> 16) & 63u];
        u32 env = i < 240 ? i : (4800 - i < 240 ? 4800 - i : 240);
        v = v * (s32)env / 240;
        blip[2 * i] = (s16)v;
        blip[2 * i + 1] = (s16)v;
        phase += step;
    }
    (void)ac97_play(blip, 4800, 2);
}

void ac97_after_sched_init(void) {
    if (!ac97.used) {
        return;
    }
    thread_create("ac97blip", ac97_blip_thread, 0, KSTACK_SIZE, true);
}

static int ac97_probe(struct pci_device *dev) {
    if (ac97.used) {
        return -1; /* one codec per machine in practice */
    }
    u32 bar0 = pci_config_read32(dev->bus, dev->slot, dev->func, 0x10);
    u32 bar1 = pci_config_read32(dev->bus, dev->slot, dev->func, 0x14);
    if ((bar0 & 1u) == 0 || (bar1 & 1u) == 0) {
        return -1; /* NAM and NABM must be I/O BARs */
    }
    struct ac97_dev *d = &ac97;
    memset(d, 0, sizeof(*d));
    d->pci = dev;
    d->nam = (u16)(bar0 & ~3u);
    d->nabm = (u16)(bar1 & ~3u);

    pci_enable_io(dev);
    pci_enable_bus_master(dev);
    pci_disable_interrupts(dev); /* INTx armed below, after install */

    /* Bring the link up: cold reset, primary codec ready, fall back
     * to a warm reset. */
    outl(d->nabm + AC97_REG_GLOB_CNT, AC97_GLOB_COLD);
    if (ac97_wait_codec_ready(d) < 0) {
        outl(d->nabm + AC97_REG_GLOB_CNT, AC97_GLOB_WARM);
        if (ac97_wait_codec_ready(d) < 0) {
            printf("ac97: codec not ready at %02x:%02x.%x\n",
                   dev->bus, dev->slot, dev->func);
            return -1;
        }
    }
    ac97_codec_write(d, AC97_REG_RESET, 0);
    u16 vid1 = ac97_codec_read(d, AC97_REG_VENDOR1);
    u16 vid2 = ac97_codec_read(d, AC97_REG_VENDOR2);

    /* 48 kHz is the AC'97 default; program it when VRA is offered. */
    if ((ac97_codec_read(d, AC97_REG_EXT_STATUS) & AC97_EXT_VRA) != 0) {
        ac97_codec_write(d, AC97_REG_FRONT_DAC_RATE, AC97_SAMPLE_RATE);
    }
    ac97_codec_write(d, AC97_REG_MASTER, ac97_volume_word(8, 8, false));
    ac97_codec_write(d, AC97_REG_PCM_OUT, ac97_volume_word(8, 8, false));
    ac97_codec_write(d, AC97_REG_HEADPHONE, ac97_volume_word(8, 8, false));

    d->bds_phys = pmm_alloc_contig(1, 1);
    d->pool_phys = pmm_alloc_contig(
        AC97_POOL_BUFS * (AC97_BUF_BYTES / PAGE_SIZE_4K), 1);
    if (d->bds_phys == 0 || d->pool_phys == 0) {
        printf("ac97: DMA buffer allocation failed\n");
        return -1;
    }
    d->bds = (struct ac97_bd *)(uintptr_t)
        vmm_phys_to_virt((phys_addr_t)d->bds_phys);
    memset(d->bds, 0, PAGE_SIZE_4K);
    d->pool = (u8 *)(uintptr_t)vmm_phys_to_virt((phys_addr_t)d->pool_phys);
    memset(d->pool, 0, AC97_POOL_BUFS * AC97_BUF_BYTES);
    sem_init(&d->op_sem, 1);
    sem_init(&d->done_sem, 0);

    outb(d->nabm + AC97_PO_CR, 0);
    outl(d->nabm + AC97_PO_BDBAR, (u32)d->bds_phys);

    /* Legacy INTx (AC'97 has no MSI): route irq_line through the
     * IOAPIC level-triggered, mirroring e1000.  If the guess is
     * wrong the completion wait simply falls back to polling SR. */
    if (dev->irq_pin != 0 && dev->irq_line != 0 &&
        (u32)dev->irq_line < IRQ_COUNT) {
        u32 irq = dev->irq_line;
        ioapic_set_gsi(irq, IRQ_BASE + irq, 0, true, true);
        if (irq_install(irq, ac97_irq_handler, d) == 0) {
            u16 cmd = pci_config_read16(dev->bus, dev->slot, dev->func, 0x04);
            cmd &= (u16)~(1u << 10); /* INTx enable */
            pci_config_write16(dev->bus, dev->slot, dev->func, 0x04, cmd);
            d->irqs_on = true;
        }
    }

    d->used = true;
    printf("ac97: codec %04x:%04x at %02x:%02x.%x (NAM 0x%x NABM 0x%x, %s)\n",
           vid1, vid2, dev->bus, dev->slot, dev->func, d->nam, d->nabm,
           d->irqs_on ? "INTx" : "polled");
    return 0;
}

static struct pci_driver ac97_driver = {
    .name = "ac97",
    .class_mask = 0xffff00u,
    .class_value = (0x04u << 16) | (0x01u << 8), /* audio, any prog-if */
    .probe = ac97_probe,
};

void ac97_driver_init(void) {
    pci_register_driver(&ac97_driver);
}
