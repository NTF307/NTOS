/* SPDX-License-Identifier: GPL-3.0-or-later
 * Copyright (C) 2026 NTF307 and NTOS contributors */
/* CMOS real-time clock and the kernel random generator.
 *
 * random_bytes(): a ChaCha20 stream keyed from an entropy pool. The pool is
 * fed with RDSEED/RDRAND when the CPU has them, plus the TSC and the timing of
 * every interrupt-driven input event (random_add_entropy). Each call re-keys
 * (fast key erasure). On a machine without RDRAND/RDSEED -- e.g. QEMU's default
 * CPU model -- the only entropy is interrupt/TSC jitter, which is weak right
 * after boot; do not derive long-term keys from it without more input. */
#include "proc.h"

/* ---- RTC ------------------------------------------------------------------------------------------ */
static uint8_t cmos(uint8_t reg) { outb(0x70, reg); return inb(0x71); }
static void cmos_w(uint8_t reg, uint8_t v) { outb(0x70, reg); outb(0x71, v); }
static ntos_spinlock rtc_lock = SPINLOCK_INIT;
static struct ntos_time_config tcfg;                  /* time zone, hardware clock in local time */
static int64_t adj;                                   /* seconds added to the hardware clock (internet time) */

static uint64_t rtc_raw(void);

/* UTC, whichever way the hardware clock is kept */
uint64_t rtc_unix_time(void)
{
    int64_t t = (int64_t)rtc_raw();
    if (tcfg.rtc_local) t -= ntos_utc_offset(&tcfg, t - (int64_t)tcfg.tz_min * 60);   /* local (with summer time) -> UTC */
    return (uint64_t)(t + adj);
}

int time_config(const struct ntos_time_config *set, struct ntos_time_config *get)
{
    if (set) {
        if (set->tz_min < -720 || set->tz_min > 840 || set->dst >= NTOS_DST_COUNT) return -NTOS_EINVAL;
        tcfg.tz_min = set->tz_min;
        tcfg.rtc_local = set->rtc_local ? 1 : 0;
        tcfg.dst = set->dst;
        static const char *const rule[NTOS_DST_COUNT] = { "none", "EU", "US", "AU", "NZ" };
        kprintf("NTOS: time: zone UTC%c%d:%02d, summer time %s, hardware clock in %s\n", tcfg.tz_min < 0 ? '-' : '+',
                (tcfg.tz_min < 0 ? -tcfg.tz_min : tcfg.tz_min) / 60, (tcfg.tz_min < 0 ? -tcfg.tz_min : tcfg.tz_min) % 60,
                rule[tcfg.dst], tcfg.rtc_local ? "local time" : "UTC");
    }
    if (get) *get = tcfg;
    return 0;
}

/* write the clock (unix seconds, UTC) in the format register B says: BCD or binary, 12 or 24 hour */
int rtc_set(uint64_t utc, int flags)
{
    if (utc < 946684800ull || utc > 4102444800ull) return -NTOS_EINVAL;     /* 2000 .. 2099: what the CMOS can hold */
    if (!(flags & NTOS_RTC_HW)) {
        adj = 0;
        adj = (int64_t)utc - (int64_t)rtc_unix_time();
        kprintf("NTOS: time: system clock corrected by %d s\n", (int)adj);
        return 0;
    }
    adj = 0;
    int64_t t = (int64_t)utc + (tcfg.rtc_local ? ntos_utc_offset(&tcfg, (int64_t)utc) : 0);
    int64_t days = t / 86400, sod = t % 86400;
    int64_t z = days + 719468, era = z / 146097, doe = z - era * 146097;
    int64_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    int64_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
    int d = (int)(doy - (153 * mp + 2) / 5 + 1), mo = (int)(mp < 10 ? mp + 3 : mp - 9);
    int year = (int)(yoe + era * 400 + (mo <= 2));
    int h = (int)(sod / 3600), m = (int)(sod / 60 % 60), s = (int)(sod % 60);
    spin_lock(&rtc_lock);
    uint8_t b = cmos(0x0B);
    int bin = (b & 4) != 0, h24 = (b & 2) != 0;
    uint8_t hv = (uint8_t)h;
    int pm = 0;
    if (!h24) { pm = h >= 12; hv = (uint8_t)(h % 12 ? h % 12 : 12); }
#define TOBCD(x) ((uint8_t)(bin ? (x) : (((x) / 10) << 4) | ((x) % 10)))
    cmos_w(0x0B, (uint8_t)(b | 0x80));                               /* SET: stop updates while writing */
    cmos_w(0x00, TOBCD(s)); cmos_w(0x02, TOBCD(m)); cmos_w(0x04, (uint8_t)(TOBCD(hv) | (pm ? 0x80 : 0)));
    cmos_w(0x07, TOBCD(d)); cmos_w(0x08, TOBCD(mo)); cmos_w(0x09, TOBCD(year % 100)); cmos_w(0x32, TOBCD(year / 100));
    cmos_w(0x0B, (uint8_t)(b & 0x7F));
#undef TOBCD
    spin_unlock(&rtc_lock);
    kprintf("NTOS: time: clock set to %d-%02d-%02d %02d:%02d:%02d%s\n", year, mo, d, h, m, s, tcfg.rtc_local ? " (local)" : " UTC");
    return 0;
}

static uint64_t rtc_raw(void)
{
    uint8_t s, m, h, d, mo, y, c, b;
    for (int tries = 0; tries < 1000 && (cmos(0x0A) & 0x80); tries++) udelay(10);
    s = cmos(0); m = cmos(2); h = cmos(4); d = cmos(7); mo = cmos(8); y = cmos(9); c = cmos(0x32); b = cmos(0x0B);
    if (!(b & 4)) {
#define BCD(x) ((uint8_t)(((x) & 15) + ((x) >> 4) * 10))
        s = BCD(s); m = BCD(m); d = BCD(d); mo = BCD(mo); y = BCD(y); c = BCD(c);
        h = (uint8_t)(BCD(h & 0x7F) | (h & 0x80));
    }
    if (!(b & 2) && (h & 0x80)) h = (uint8_t)(((h & 0x7F) % 12) + 12);
    int year = (c >= 19 && c <= 30 ? c : 20) * 100 + y;
    /* days from civil (Howard Hinnant) */
    int64_t yy = year - (mo <= 2);
    int64_t era = (yy >= 0 ? yy : yy - 399) / 400;
    int64_t yoe = yy - era * 400;
    int64_t doy = (153 * (mo + (mo > 2 ? -3 : 9)) + 2) / 5 + d - 1;
    int64_t doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
    int64_t days = era * 146097 + doe - 719468;
    return (uint64_t)(days * 86400 + h * 3600 + m * 60 + s);
}

/* ---- random ----------------------------------------------------------------------------------------- */
static ntos_spinlock rng_lock = SPINLOCK_INIT;
static uint32_t key[8], counter[2], pool_idx;
static int rng_hw = -1;                          /* bit0 RDRAND, bit1 RDSEED */

static inline uint32_t rotl(uint32_t v, int n) { return (v << n) | (v >> (32 - n)); }

static void chacha_block(uint32_t out[16], const uint32_t k[8], const uint32_t ctr[2])
{
    uint32_t s[16] = { 0x61707865, 0x3320646e, 0x79622d32, 0x6b206574, k[0], k[1], k[2], k[3], k[4], k[5], k[6], k[7],
                       ctr[0], ctr[1], 0x4e544f53, 0x20534f20 };
    uint32_t x[16];
    memcpy(x, s, sizeof x);
#define QR(a, b, c, d) a += b; d ^= a; d = rotl(d, 16); c += d; b ^= c; b = rotl(b, 12); \
                       a += b; d ^= a; d = rotl(d, 8);  c += d; b ^= c; b = rotl(b, 7)
    for (int i = 0; i < 10; i++) {
        QR(x[0], x[4], x[8], x[12]); QR(x[1], x[5], x[9], x[13]); QR(x[2], x[6], x[10], x[14]); QR(x[3], x[7], x[11], x[15]);
        QR(x[0], x[5], x[10], x[15]); QR(x[1], x[6], x[11], x[12]); QR(x[2], x[7], x[8], x[13]); QR(x[3], x[4], x[9], x[14]);
    }
    for (int i = 0; i < 16; i++) out[i] = x[i] + s[i];
}

static void mix(uint64_t v)                      /* caller holds rng_lock */
{
    uint32_t i = pool_idx++ & 7;
    key[i] = rotl(key[i] ^ (uint32_t)v, 7) * 0x9E3779B1u + (uint32_t)(v >> 32);
    key[(i + 3) & 7] ^= rotl(key[i], 13);
}

static int hw_probe(void)
{
    uint32_t a, b, c, d;
    int f = 0;
    cpuid(1, 0, &a, &b, &c, &d);
    if (c & (1u << 30)) f |= 1;
    cpuid(0, 0, &a, &b, &c, &d);
    if (a >= 7) { cpuid(7, 0, &a, &b, &c, &d); if (b & (1u << 18)) f |= 2; }
    return f;
}

static int hw_word(uint64_t *v)
{
    uint8_t ok = 0;
    if (rng_hw & 2) {
        for (int i = 0; i < 10 && !ok; i++) __asm__ volatile("rdseed %0; setc %1" : "=r"(*v), "=qm"(ok) :: "cc");
        if (ok) return 1;
    }
    if (rng_hw & 1) {
        for (int i = 0; i < 10 && !ok; i++) __asm__ volatile("rdrand %0; setc %1" : "=r"(*v), "=qm"(ok) :: "cc");
        if (ok) return 1;
    }
    return 0;
}

void random_add_entropy(uint64_t v)
{
    spin_lock(&rng_lock);
    mix(v ^ (rdtsc() << 17));
    spin_unlock(&rng_lock);
}

void random_bytes(void *buf, size_t n)
{
    uint8_t *o = buf;
    spin_lock(&rng_lock);
    if (rng_hw < 0) rng_hw = hw_probe();
    for (int i = 0; i < 2; i++) { uint64_t v; if (hw_word(&v)) mix(v); }
    mix(rdtsc());
    mix(time_ms());
    while (n) {
        uint32_t blk[16];
        chacha_block(blk, key, counter);
        if (++counter[0] == 0) counter[1]++;
        size_t c = n < 32 ? n : 32;               /* first 32 bytes out, the rest re-keys (key erasure) */
        memcpy(o, blk, c);
        memcpy(key, blk + 8, 32);
        o += c; n -= c;
    }
    spin_unlock(&rng_lock);
}
