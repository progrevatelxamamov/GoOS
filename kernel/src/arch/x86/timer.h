/* Timer: PIT / APIC timer / TSC. */
#ifndef GOOS_ARCH_X86_TIMER_H
#define GOOS_ARCH_X86_TIMER_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void timer_init(void);
u64  timer_monotonic_ns(void);
u64  timer_ticks(void);
u64  timer_tsc_hz(void);
u64  timer_tick_hz(void);
void timer_sleep_ms(u64 ms);
void timer_tick_handler(void *frame);
void timer_set_tick_hz(u64 hz);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_ARCH_X86_TIMER_H */
