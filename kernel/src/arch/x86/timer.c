#include <compiler.h>
#include <arch/x86/timer.h>
#include <arch/x86/cpu.h>
#include <arch/x86/apic.h>
#include <arch/x86/ioapic.h>
#include <arch/x86/interrupt.h>
#include <mm/vmm.h>
#include <stdio.h>
#include <limine.h>

#define PIT_CHANNEL0 0x40
#define PIT_CHANNEL1 0x41
#define PIT_CHANNEL2 0x42
#define PIT_MODE     0x43
#define PIT_FREQ     1193182ULL

#define PIT_ACCESS_LO   0x10
#define PIT_ACCESS_HI   0x20
#define PIT_ACCESS_BOTH 0x30
#define PIT_MODE_0      0x00
#define PIT_MODE_2      0x04
#define PIT_BINARY      0x00
#define PIT_BCD         0x01

static u64 tick_count = 0;
static u64 tick_hz_val = 100;
static u64 tsc_hz_val = 0;
static u64 tsc_at_tick = 0;
static u64 ns_at_tick = 0;

static void pit_set_count(u8 channel, u16 count) {
    outb(PIT_MODE, (u8)(PIT_ACCESS_BOTH | PIT_MODE_2 | (channel << 6) | PIT_BINARY));
    io_wait();
    outb(PIT_CHANNEL0 + channel, (u8)(count & 0xff));
    io_wait();
    outb(PIT_CHANNEL0 + channel, (u8)((count >> 8) & 0xff));
    io_wait();
}

static u16 pit_read_count(u8 channel) {
    outb(PIT_MODE, (u8)(0xe0 | (channel << 6))); /* latch */
    u8 lo = inb(PIT_CHANNEL0 + channel);
    u8 hi = inb(PIT_CHANNEL0 + channel);
    return (u16)(lo | (hi << 8));
}

static void pit_set_freq(u64 hz) {
    u64 div = PIT_FREQ / hz;
    if (div < 1) {
        div = 1;
    }
    if (div > 65536) {
        div = 65536;
    }
    outb(PIT_MODE, (u8)(PIT_ACCESS_BOTH | PIT_MODE_2 | PIT_BINARY));
    io_wait();
    outb(PIT_CHANNEL0, (u8)(div & 0xff));
    io_wait();
    outb(PIT_CHANNEL0, (u8)((div >> 8) & 0xff));
    io_wait();
}

u64 timer_tsc_hz(void) {
    return tsc_hz_val;
}

u64 timer_tick_hz(void) {
    return tick_hz_val;
}

void timer_set_tick_hz(u64 hz) {
    tick_hz_val = hz;
}

u64 timer_ticks(void) {
    return tick_count;
}

u64 timer_monotonic_ns(void) {
    u64 tsc = rdtsc();
    u64 ticks = tick_count;
    u64 base_ns;
    if (tsc_hz_val != 0) {
        u64 delta = tsc - tsc_at_tick;
        /* Split the division so no 128-bit arithmetic is needed. */
        u64 sec = delta / tsc_hz_val;
        u64 rem = delta % tsc_hz_val;
        base_ns = sec * 1000000000ULL + rem * 1000000000ULL / tsc_hz_val;
        base_ns += ns_at_tick;
    } else {
        base_ns = ticks * 1000000000ULL / (tick_hz_val ? tick_hz_val : 100);
    }
    return base_ns;
}

void timer_sleep_ms(u64 ms) {
    u64 target = timer_monotonic_ns() + ms * 1000000ULL;
    while (timer_monotonic_ns() < target) {
        go_cpu_relax();
    }
}

static void timer_irq(u32 irq, struct interrupt_frame *frame, void *arg) {
    (void)irq;
    (void)frame;
    (void)arg;
    tick_count++;
    tsc_at_tick = rdtsc();
    ns_at_tick = tick_count * 1000000000ULL / (tick_hz_val ? tick_hz_val : 100);
    extern void sched_tick(u64 now_ns);
    sched_tick(timer_monotonic_ns());
}

void timer_tick_handler(void *frame) {
    (void)frame;
}

/* Calibrate the TSC against the PIT. */
static u64 calibrate_tsc(void) {
    /* One-shot, terminal-count mode, ~10 ms. */
    const u16 count = 11932;
    outb(PIT_MODE, (u8)(PIT_ACCESS_BOTH | PIT_MODE_0 | PIT_BINARY));
    io_wait();
    outb(PIT_CHANNEL0, (u8)(count & 0xff));
    io_wait();
    outb(PIT_CHANNEL0, (u8)((count >> 8) & 0xff));
    io_wait();

    u64 tsc_start = rdtsc();
    while (pit_read_count(0) != 0) {
        go_cpu_relax();
    }
    u64 tsc_end = rdtsc();
    u64 ticks = (u64)count;
    u64 hz = (tsc_end - tsc_start) * (PIT_FREQ / ticks);
    return hz;
}

void timer_init(void) {
    u64 tsc = 0;
    /* Prefer the bootloader-provided TSC frequency. */
    extern struct limine_tsc_frequency_response *go_tsc_response;
    if (go_tsc_response != 0 && go_tsc_response->frequency != 0) {
        tsc = go_tsc_response->frequency;
    } else {
        tsc = calibrate_tsc();
    }
    tsc_hz_val = tsc;
    tick_hz_val = 100;
    tick_count = 0;
    tsc_at_tick = rdtsc();
    ns_at_tick = 0;

    pit_set_freq(tick_hz_val);
    ioapic_set_gsi(0, IRQ_BASE + 0, 0, false, false);
    irq_install(0, timer_irq, 0);
    ioapic_unmask(0);

    printf("timer: tick %llu Hz, TSC %llu MHz\n",
           (unsigned long long)tick_hz_val, (unsigned long long)(tsc_hz_val / 1000000));
}
