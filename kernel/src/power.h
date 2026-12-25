/* Machine power control: reboot via the ACPI FADT reset register
 * (keyboard-controller fallback), poweroff via ACPI S5, and a plain
 * halt.  All noreturn. */
#ifndef GOOS_POWER_H
#define GOOS_POWER_H

#ifdef __cplusplus
extern "C" {
#endif

void kernel_reboot(void) __attribute__((noreturn));
void kernel_poweroff(void) __attribute__((noreturn));
void kernel_halt(void) __attribute__((noreturn));

#ifdef __cplusplus
}
#endif

#endif /* GOOS_POWER_H */
