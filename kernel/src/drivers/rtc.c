/*
 * CMOS RTC driver: reads the battery-backed clock (ports 0x70/0x71)
 * at boot and anchors an offset to timer_monotonic_ns(), giving a
 * smooth CLOCK_REALTIME.  BCD/12-hour formats, century register and
 * update-in-progress races are handled; insane readings (no battery,
 * VM without RTC) make rtc_present() false and realtime falls back
 * to monotonic uptime.
 */

#include <drivers/rtc.h>
#include <arch/x86/cpu.h>
#include <arch/x86/timer.h>
#include <compiler.h>
#include <stdio.h>
#include <string.h>

#define RTC_IDX_PORT 0x70u
#define RTC_DAT_PORT 0x71u

#define RTC_REG_SEC     0x00u
#define RTC_REG_MIN     0x02u
#define RTC_REG_HOUR    0x04u
#define RTC_REG_DOM     0x07u
#define RTC_REG_MONTH   0x08u
#define RTC_REG_YEAR    0x09u
#define RTC_REG_A       0x0au
#define RTC_REG_B       0x0bu
#define RTC_REG_CENTURY 0x32u

#define RTC_A_UIP  0x80u /* update in progress */
#define RTC_B_DM   0x04u /* data mode: 1 = binary, 0 = BCD */
#define RTC_B_24H  0x02u /* 1 = 24-hour mode */

static bool rtc_ok;
static s64 realtime_offset_ns; /* rtc_unix_ns - monotonic_ns at init */

static u8 cmos_read(u8 reg) {
    outb((u16)RTC_IDX_PORT, (u8)(reg | 0x80u)); /* NMI off while reading */
    return inb((u16)RTC_DAT_PORT);
}

static u8 bcd_to_bin(u8 v) {
    return (u8)((v & 0x0fu) + (v >> 4) * 10u);
}

/* Proleptic Gregorian calendar helpers (Hinnant's algorithms). */
static u32 days_from_civil(s32 y, u32 m, u32 d) {
    y -= m <= 2;
    const s32 era = (y >= 0 ? y : y - 399) / 400;
    const u32 yoe = (u32)(y - era * 400);
    const u32 doy = (153u * (m + (m > 2 ? -3u : 9u)) + 2u) / 5u + d - 1;
    const u32 doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;
    return (u32)(era * 146097 + (s32)doe - 719468);
}

static void civil_from_days(u32 z, u32 *yy, u32 *mm, u32 *dd) {
    u32 zz = z + 719468u;
    u32 era = zz / 146097u;
    u32 doe = zz - era * 146097u;
    u32 yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    u32 y = yoe + era * 400u;
    u32 doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    u32 mp = (5u * doy + 2u) / 153u;
    u32 d = doy - (153u * mp + 2u) / 5u + 1u;
    u32 m = mp + (mp < 10u ? 3u : -9u);
    *yy = y + (m <= 2u ? 1u : 0u);
    *mm = m;
    *dd = d;
}

struct rtc_fields {
    u32 year, month, day, hour, min, sec;
};

static bool rtc_read_fields(struct rtc_fields *f) {
    /* Wait for a non-updating window, read all fields, and require
     * the seconds value to be stable across a second read (guards
     * against a rollover mid-read). */
    for (int attempt = 0; attempt < 20; attempt++) {
        for (u32 spin = 0; spin < 100000u; spin++) {
            if ((cmos_read(RTC_REG_A) & RTC_A_UIP) == 0) {
                break;
            }
            go_cpu_relax();
        }
        u8 regb = cmos_read(RTC_REG_B);
        bool binary = (regb & RTC_B_DM) != 0;
        bool h24 = (regb & RTC_B_24H) != 0;

        u8 raw_sec = cmos_read(RTC_REG_SEC);
        u8 raw_min = cmos_read(RTC_REG_MIN);
        u8 raw_hour = cmos_read(RTC_REG_HOUR);
        u8 raw_dom = cmos_read(RTC_REG_DOM);
        u8 raw_mon = cmos_read(RTC_REG_MONTH);
        u8 raw_year = cmos_read(RTC_REG_YEAR);
        u8 raw_cent = cmos_read(RTC_REG_CENTURY);

        if (cmos_read(RTC_REG_SEC) != raw_sec) {
            continue; /* rolled over mid-read: retry */
        }

        u32 sec = binary ? raw_sec : bcd_to_bin(raw_sec);
        u32 min = binary ? raw_min : bcd_to_bin(raw_min);
        u32 hour = raw_hour;
        bool pm = false;
        if (!h24) {
            pm = (hour & 0x80u) != 0;
            hour &= 0x7fu;
        }
        hour = binary ? hour : bcd_to_bin((u8)hour);
        if (!h24) {
            if (pm && hour < 12u) {
                hour += 12u;
            } else if (!pm && hour == 12u) {
                hour = 0;
            }
        }
        u32 dom = binary ? raw_dom : bcd_to_bin(raw_dom);
        u32 mon = binary ? raw_mon : bcd_to_bin(raw_mon);
        u32 yr = binary ? raw_year : bcd_to_bin(raw_year);
        u32 cent = binary ? raw_cent : bcd_to_bin(raw_cent);

        u32 year;
        if (cent >= 15u && cent <= 25u) {
            year = cent * 100u + yr;
        } else {
            year = (yr >= 80u) ? 1900u + yr : 2000u + yr;
        }
        if (year < 1980u || year > 2100u || mon < 1u || mon > 12u ||
            dom < 1u || dom > 31u || hour > 23u || min > 59u || sec > 60u) {
            return false;
        }
        f->year = year;
        f->month = mon;
        f->day = dom;
        f->hour = hour;
        f->min = min;
        f->sec = sec;
        return true;
    }
    return false;
}

static u64 fields_to_unix(const struct rtc_fields *f) {
    u64 days = days_from_civil((s32)f->year, f->month, f->day);
    return days * 86400ull + (u64)f->hour * 3600ull +
           (u64)f->min * 60ull + f->sec;
}

void rtc_init(void) {
    struct rtc_fields f;
    if (!rtc_read_fields(&f)) {
        printf("rtc: no sane CMOS clock, realtime = uptime\n");
        rtc_ok = false;
        return;
    }
    u64 unix_sec = fields_to_unix(&f);
    realtime_offset_ns =
        (s64)(unix_sec * 1000000000ull) - (s64)timer_monotonic_ns();
    rtc_ok = true;

    u32 y, m, d;
    civil_from_days(days_from_civil((s32)f.year, f.month, f.day), &y, &m, &d);
    printf("rtc: %04u-%02u-%02u %02u:%02u:%02u UTC (unix %llu)\n", y, m, d,
           f.hour, f.min, f.sec, (unsigned long long)unix_sec);
}

bool rtc_present(void) {
    return rtc_ok;
}

u64 rtc_realtime_ns(void) {
    u64 mono = timer_monotonic_ns();
    if (!rtc_ok) {
        return mono;
    }
    return (u64)((s64)mono + realtime_offset_ns);
}

u64 rtc_unix_time(void) {
    return rtc_realtime_ns() / 1000000000ull;
}
