#include <compiler.h>
#include <arch/x86/apic.h>
#include <arch/x86/cpu.h>
#include <arch/x86/ioapic.h>
#include <mm/vmm.h>
#include <arch.h>
#include <stdio.h>

#define APIC_BASE_PHYS 0xfee00000UL

static volatile u32 *apic_mmio = 0;
static bool x2apic = false;
static u32 apic_id_val = 0;
static u32 apic_timer_freq_val = 0;

u32 apic_read(u32 reg) {
    if (x2apic) {
        u32 lo, hi;
        __asm__ __volatile__("rdmsr" : "=a"(lo), "=d"(hi)
                             : "c"((u32)(APIC_X2APIC_MSR + reg)));
        return lo;
    }
    if (apic_mmio == 0) {
        return 0;
    }
    return apic_mmio[reg / 4];
}

void apic_write(u32 reg, u32 value) {
    if (x2apic) {
        u32 lo = value;
        u32 hi = 0;
        __asm__ __volatile__("wrmsr" : : "a"(lo), "d"(hi),
                             "c"((u32)(APIC_X2APIC_MSR + reg)));
        return;
    }
    if (apic_mmio == 0) {
        return;
    }
    apic_mmio[reg / 4] = value;
}

bool apic_is_x2(void) {
    return x2apic;
}

u32 apic_id(void) {
    return apic_id_val;
}

void apic_enable(void) {
    /* Enable the local APIC and map spurious interrupts to vector 0xff. */
    apic_write(APIC_REG_SVR, APIC_SVR_ENABLE | 0xff);
}

void apic_init(u32 cpu_id) {
    (void)cpu_id;
    u32 eax, ebx, ecx, edx;
    cpuid(1, 0, &eax, &ebx, &ecx, &edx);

    if ((ecx & (1u << 21)) && (rdmsr(APIC_BASE_MSR) & APIC_BASE_X2APIC)) {
        x2apic = true;
        apic_id_val = apic_read(APIC_REG_ID);
    } else {
        x2apic = false;
        u64 base = rdmsr(APIC_BASE_MSR);
        base |= APIC_BASE_ENABLE | APIC_BASE_BSP;
        wrmsr(APIC_BASE_MSR, base);
        apic_mmio = (volatile u32 *)vmm_map_mmio((phys_addr_t)APIC_BASE_PHYS, PAGE_SIZE);
        apic_id_val = apic_read(APIC_REG_ID) >> 24;
    }
    apic_enable();
}

void apic_eoi(void) {
    apic_write(APIC_REG_EOI, 0);
}

void apic_send_ipi(u32 dest_apic_id, u32 vector, u32 delivery, bool assert, bool level) {
    u32 icr_low = vector | (delivery << 8) | (assert ? (1u << 14) : 0)
                | (level ? (1u << 15) : 0);
    if (x2apic) {
        u64 icr = (u64)icr_low | ((u64)dest_apic_id << 32);
        u32 lo = (u32)icr, hi = (u32)(icr >> 32);
        __asm__ __volatile__("wrmsr" : : "a"(lo), "d"(hi),
                             "c"((u32)(APIC_X2APIC_MSR + APIC_REG_ICR)));
        return;
    }
    apic_write(APIC_REG_ICR2, dest_apic_id << 24);
    apic_write(APIC_REG_ICR, icr_low);
    while (apic_read(APIC_REG_ICR) & (1u << 12)) {
        go_cpu_relax();
    }
}

void apic_send_init(u32 dest_apic_id) {
    apic_send_ipi(dest_apic_id, 0, ICR_DELIVERY_INIT, true, false);
}

void apic_send_sipi(u32 dest_apic_id, u32 vector) {
    apic_send_ipi(dest_apic_id, vector, ICR_DELIVERY_SIPI, true, false);
}

void apic_send_nmi(u32 dest_apic_id) {
    apic_send_ipi(dest_apic_id, 0, ICR_DELIVERY_NMI, true, false);
}

void apic_timer_set_periodic(u32 vector, u32 divisor, u32 interval) {
    apic_write(APIC_REG_TIMER_DCR, divisor & 0xf);
    apic_write(APIC_REG_LVT_TIMER, (u32)vector | (1u << 17));
    apic_write(APIC_REG_TIMER_ICR, interval);
}

void apic_timer_stop(void) {
    apic_write(APIC_REG_TIMER_ICR, 0);
    apic_write(APIC_REG_LVT_TIMER, 0x10000);
}

u32 apic_timer_calibrate(u64 tsc_hz) {
    /* Measure how many APIC timer ticks (divide by 1) elapse during a
     * ~10 ms TSC window, then scale up to ticks per second. */
    apic_write(APIC_REG_TIMER_DCR, 0xb); /* divide by 1 */
    apic_write(APIC_REG_LVT_TIMER, 0x10000); /* masked */
    apic_write(APIC_REG_TIMER_ICR, 0xffffffff);
    u64 tsc_start = rdtsc();
    u32 ccr_start = apic_read(APIC_REG_TIMER_CCR);
    u64 window = tsc_hz / 100;
    if (window == 0) {
        window = 1;
    }
    while (rdtsc() - tsc_start < window) {
        go_cpu_relax();
    }
    u64 tsc_end = rdtsc();
    u32 ccr_end = apic_read(APIC_REG_TIMER_CCR);
    u64 tsc_delta = tsc_end - tsc_start;
    u64 elapsed = (u64)(ccr_start - ccr_end);
    apic_timer_stop();
    if (tsc_delta == 0 || elapsed == 0) {
        return 0;
    }
    u64 apic_freq = elapsed * tsc_hz / tsc_delta;
    apic_timer_freq_val = (u32)apic_freq;
    return apic_timer_freq_val;
}

u32 apic_timer_freq(void) {
    return apic_timer_freq_val;
}
