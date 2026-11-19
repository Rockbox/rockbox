/*
 * Rockbox virtual platform (RBVP): real-time clock, a counter of seconds since
 * 1970-01-01 00:00:00 that QEMU keeps running. Rockbox has no time zones, so
 * the clock shows UTC until it is set in the settings.
 */
#include "system.h"
#include "rtc.h"
#include "timefuncs.h"
#include <time.h>

#define RTC_REG(off)        RBVP_REG(RBVP_RTC_BASE, off)

void rtc_init(void)
{
}

int rtc_read_datetime(struct tm *tm)
{
    time_t t = RTC_REG(RBVP_RTC_TIME);

    gmtime_r(&t, tm);
    return 1;
}

int rtc_write_datetime(const struct tm *tm)
{
    RTC_REG(RBVP_RTC_TIME) = mktime((struct tm *)tm);
    return 1;
}
