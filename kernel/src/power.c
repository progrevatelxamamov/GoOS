/*
 * Reboot / poweroff / halt.
 *
 * Reboot prefers the FADT reset register through uACPI
 * (uacpi_reboot), then the 8042 keyboard controller's CPU-reset
 * command (port 0x64 <- 0xFE), then parks with interrupts off.
 * Poweroff enters ACPI S5 through uACPI; if that fails we park the
 * same way (visible on the console, never a silent hang in
 * userspace terms: the reboot syscall simply does not return).
 */

#include <power.h>
#include <arch/x86/cpu.h>
#include <compiler.h>
#include <stdio.h>

#include <uacpi/sleep.h>

static void power_park(void) __attribute__((noreturn));
static void power_park(void) {
    __asm__ volatile("cli");
    for (;;) {
        __asm__ volatile("hlt");
    }
}

void kernel_poweroff(void) {
    printf("power: shutting down (ACPI S5)\n");
    __asm__ volatile("cli");
    uacpi_status st = uacpi_enter_sleep_state_simple(UACPI_SLEEP_STATE_S5);
    printf("power: S5 entry failed (status %u), halting\n", (unsigned)st);
    power_park();
}

void kernel_reboot(void) {
    printf("power: rebooting\n");
    __asm__ volatile("cli");
    if (uacpi_reboot() == UACPI_STATUS_OK) {
        power_park(); /* reset pending: give firmware a moment */
    }
    /* 8042 fallback: drain the output buffer, then pulse reset. */
    for (u32 spin = 0; spin < 100000u; spin++) {
        if ((inb(0x64) & 1u) != 0) {
            (void)inb(0x60);
        } else {
            break;
        }
        go_cpu_relax();
    }
    outb(0x64, 0xFE);
    power_park();
}

void kernel_halt(void) {
    printf("power: halted\n");
    power_park();
}
