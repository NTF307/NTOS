/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* The few libc functions QuickJS asks for that NTOS's lib/u does not have: strtod (QuickJS's own js_atod), time (UTC only),
 * entropy from the cycle counter and the clock, errno, vfprintf. Compiled with the shim headers in shim/. */
#include <ntos.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/time.h>
#include <errno.h>
#include <math.h>
#include "dtoa.h"

int errno;

double strtod(const char *s, char **end)
{
    JSATODTempMem tmp;
    return js_atod(s, (const char **)end, 10, 0, &tmp);
}

int vfprintf(FILE *f, const char *fmt, va_list ap) { return vdprintf(f->fd, fmt, ap); }

size_t malloc_usable_size(void *p) { (void)p; return 0; }

time_t time(time_t *t)
{
    time_t v = (time_t)sys_rtc_time();
    if (t) *t = v;
    return v;
}

int clock_gettime(int id, struct timespec *ts)
{
    uint64_t ms = id == CLOCK_MONOTONIC ? sys_time_ms() : sys_rtc_time() * 1000 + sys_time_ms() % 1000;
    ts->tv_sec = (time_t)(ms / 1000);
    ts->tv_nsec = (long)(ms % 1000) * 1000000;
    return 0;
}

int gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    uint64_t ms = sys_rtc_time() * 1000 + sys_time_ms() % 1000;
    tv->tv_sec = (time_t)(ms / 1000);
    tv->tv_usec = (long)(ms % 1000) * 1000;
    return 0;
}

struct tm *gmtime_r(const time_t *tp, struct tm *o)
{
    long long t = *tp, days = t / 86400, rem = t % 86400;
    if (rem < 0) { rem += 86400; days--; }
    o->tm_hour = (int)(rem / 3600); o->tm_min = (int)(rem % 3600 / 60); o->tm_sec = (int)(rem % 60);
    o->tm_wday = (int)((days + 4) % 7); if (o->tm_wday < 0) o->tm_wday += 7;
    long long z = days + 719468, era = (z >= 0 ? z : z - 146096) / 146097;      /* civil-from-days */
    long long doe = z - era * 146097, yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long long y = yoe + era * 400, doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    long long d = doy - (153 * mp + 2) / 5 + 1, m = mp < 10 ? mp + 3 : mp - 9;
    if (m <= 2) y++;
    o->tm_year = (int)(y - 1900); o->tm_mon = (int)(m - 1); o->tm_mday = (int)d;
    static const int cum[] = { 0, 31, 59, 90, 120, 151, 181, 212, 243, 273, 304, 334 };
    int leap = (y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
    o->tm_yday = cum[m - 1] + (int)d - 1 + (leap && m > 2);
    o->tm_isdst = 0; o->tm_gmtoff = 0; o->tm_zone = "UTC";
    return o;
}

struct tm *localtime_r(const time_t *t, struct tm *o) { return gmtime_r(t, o); }

time_t mktime(struct tm *tm)
{
    long long y = tm->tm_year + 1900LL + tm->tm_mon / 12, m = tm->tm_mon % 12;
    if (m < 0) { m += 12; y--; }
    y -= m < 2;
    long long era = (y >= 0 ? y : y - 399) / 400, yoe = y - era * 400, mp = (m + 9) % 12;
    long long doy = (153 * mp + 2) / 5 + tm->tm_mday - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    long long days = era * 146097 + doe - 719468;
    return (time_t)(days * 86400 + tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec);
}

int getentropy(void *buf, size_t n)
{
    uint8_t *p = buf;
    uint64_t x = sys_time_ms() * 0x9E3779B97F4A7C15ull ^ sys_rtc_time();
    unsigned lo, hi;
    __asm__ volatile("rdtsc" : "=a"(lo), "=d"(hi));
    x ^= ((uint64_t)hi << 32) | lo;
    for (size_t i = 0; i < n; i++) { x ^= x << 13; x ^= x >> 7; x ^= x << 17; p[i] = (uint8_t)(x >> 24); }
    return 0;
}

#undef sqrt
double sqrt(double x) { double r; __asm__("sqrtsd %1, %0" : "=x"(r) : "x"(x)); return r; }
