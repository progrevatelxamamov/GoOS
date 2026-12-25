/* MC146818 RTC: wall-clock time from CMOS registers, synced to the
 * monotonic timer so realtime readings advance smoothly between
 * one-second RTC ticks. */
#ifndef GOOS_DRIVERS_RTC_H
#define GOOS_DRIVERS_RTC_H

#include <base.h>

#ifdef __cplusplus
extern "C" {
#endif

void rtc_init(void);
bool rtc_present(void);

/* Seconds since the Unix epoch (realtime clock). */
u64 rtc_unix_time(void);

/* Realtime nanoseconds: monotonic_ns + (rtc_epoch - monotonic at
 * init), so sub-second fractions come from the timer, not the
 * 1-second-granularity CMOS clock. */
u64 rtc_realtime_ns(void);

#ifdef __cplusplus
}
#endif

#endif /* GOOS_DRIVERS_RTC_H */
