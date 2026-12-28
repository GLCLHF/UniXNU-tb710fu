/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host tests for Tb710fuRtcCore.c against a modelled v7 arbiter with a running counter. */
#include <stdio.h>
#include <string.h>

#include "Tb710fuRtcCore.h"

static unsigned checks, failures;
#define CHECK(x) do { ++checks; if (!(x)) { ++failures; printf("FAIL %d: %s\n", __LINE__, #x); } } while (0)

#define APID 7u
#define HZ   UINT64_C(24000000)
#define DAY  UINT64_C(86400)
#define FLOOR UINT64_C(1766681372) /* 2025-12-25T16:49:32Z */

enum { CORE, OBS, CNFG };
static struct {
    int core, obs, cnfg;
    uint32_t counter, rdata, status;
    uint8_t control;
    unsigned reads, tick_every, fail_at, writes_other;
    uint32_t fail_status;
} m;

static uint32_t rd(void *ctx, void *w, uint32_t off)
{
    (void)ctx;
    if (w == &m.core) {
        if (off == 0u) return TB710FU_SPMI_VERSION_V7_MIN;
        if (off == TB710FU_SPMI_FEATURES) return 16u;
        return off == TB710FU_SPMI_APID_MAP + 4u * APID ? TB710FU_RTC_PPID << 8 : 0u;
    }
    if (w == &m.cnfg) return 0u;
    if (off == TB710FU_SPMI_OBS_APID_STRIDE * APID + TB710FU_SPMI_STATUS) return m.status;
    if (off == TB710FU_SPMI_OBS_APID_STRIDE * APID + TB710FU_SPMI_RDATA0) return m.rdata;
    return 0u;
}

static void wr(void *ctx, void *w, uint32_t off, uint32_t value)
{
    const uint8_t reg = (uint8_t)(value >> 4);

    (void)ctx;
    /* The only legal write is a read command on the RTC's own observer channel. */
    if (w != &m.obs || off != TB710FU_SPMI_OBS_APID_STRIDE * APID ||
        value >> 27 != TB710FU_SPMI_OP_EXT_READL) { ++m.writes_other; return; }
    ++m.reads;
    m.status = m.fail_at && m.reads == m.fail_at ? m.fail_status : TB710FU_SPMI_STATUS_DONE;
    m.rdata = 0u;
    if (reg == TB710FU_RTC_CTRL) m.rdata = m.control;
    else if (reg >= TB710FU_RTC_READ && reg < TB710FU_RTC_READ + 4u)
        m.rdata = (m.counter >> (8u * (reg - TB710FU_RTC_READ))) & 0xFFu;
    if (m.tick_every && m.reads % m.tick_every == 0u) ++m.counter;
}

static struct tb710fu_spmi bus(void)
{
    struct tb710fu_spmi s = {&m.core, &m.obs, &m.cnfg, 0u, rd, wr, NULL, NULL};
    return s;
}

static void reset(uint32_t counter)
{
    memset(&m, 0, sizeof(m));
    m.counter = counter;
    m.control = TB710FU_RTC_CTRL_ENABLE;
}

static void test_counter(void)
{
    struct tb710fu_spmi s = bus();
    uint32_t v = 0u;
    int apid = -1;

    reset(0x12345678u);
    CHECK(tb710fu_spmi_find_apid(&s, TB710FU_RTC_PPID, &apid) == 0 && apid == (int)APID);
    CHECK(tb710fu_rtc_read_counter(&s, apid, &v) == 0 && v == 0x12345678u && m.reads == 6u);

    /* A carry at every possible position of the read must never give a torn value. */
    for (unsigned at = 1u; at <= 6u; ++at) {
        reset(0x00FFFFFFu);
        m.tick_every = at;
        v = 0u;
        const int rc = tb710fu_rtc_read_counter(&s, apid, &v);
        CHECK(rc == 0 && v >= 0x00FFFFFFu && v <= m.counter);
    }
    reset(5u); m.control = 0x7Fu; v = 99u;
    CHECK(tb710fu_rtc_read_counter(&s, apid, &v) == TB710FU_RTC_STOPPED && v == 99u);
    for (unsigned at = 1u; at <= 6u; ++at) {
        reset(5u); m.fail_at = at; m.fail_status = 0u; v = 99u;
        CHECK(tb710fu_rtc_read_counter(&s, apid, &v) == TB710FU_RTC_TIMEOUT && v == 99u && m.reads == at);
        reset(5u); m.fail_at = at; m.fail_status = TB710FU_SPMI_STATUS_DONE | 2u; v = 99u;
        CHECK(tb710fu_rtc_read_counter(&s, apid, &v) == TB710FU_RTC_BUS && v == 99u);
    }
    CHECK(tb710fu_rtc_read_counter(&s, -1, &v) == TB710FU_RTC_ARGUMENT);
    CHECK(m.writes_other == 0u);
}

static void test_epoch(void)
{
    struct tb710fu_rtc_offset o = {0, 0u, 0u}, saved = {0, 0u, 0u}, back;
    uint8_t rec[TB710FU_RTC_RECORD_BYTES];
    uint64_t utc = 0u;

    /* Raw counter: only from the build date up to the upper bound. */
    CHECK(tb710fu_rtc_resolve(1000u, &o, FLOOR, &utc) == TB710FU_RTC_FALLBACK);
    CHECK(tb710fu_rtc_resolve((uint32_t)FLOOR - 1u, &o, FLOOR, &utc) == TB710FU_RTC_FALLBACK);
    CHECK(tb710fu_rtc_resolve((uint32_t)FLOOR, &o, FLOOR, &utc) == TB710FU_RTC_RAW && utc == FLOOR);
    CHECK(tb710fu_rtc_resolve((uint32_t)(FLOOR + TB710FU_RTC_SPAN), &o, FLOOR, &utc) == TB710FU_RTC_RAW);
    CHECK(tb710fu_rtc_resolve((uint32_t)(FLOOR + TB710FU_RTC_SPAN + 1u), &o, FLOOR, &utc) == TB710FU_RTC_FALLBACK);
    CHECK(tb710fu_rtc_resolve(1700000000u, &o, 0u, &utc) == TB710FU_RTC_FALLBACK);

    /* Learned offset, positive and negative. */
    CHECK(!tb710fu_rtc_learn(1000u, 0u, FLOOR, &o) && !o.valid);
    CHECK(tb710fu_rtc_learn(1000u, FLOOR + 50u, FLOOR, &o));
    CHECK(tb710fu_rtc_resolve(1000u + 3600u, &o, FLOOR, &utc) == TB710FU_RTC_OFFSET && utc == FLOOR + 3650u);
    CHECK(tb710fu_rtc_resolve(999u, &o, FLOOR, &utc) == TB710FU_RTC_FALLBACK); /* counter reset */
    CHECK(tb710fu_rtc_resolve(2000u, &o, FLOOR + DAY, &utc) == TB710FU_RTC_FALLBACK); /* older than the kernel */
    CHECK(tb710fu_rtc_learn(4000000000u, FLOOR + 7u, FLOOR, &o) && o.offset < 0);
    CHECK(tb710fu_rtc_resolve(4000000010u, &o, FLOOR, &utc) == TB710FU_RTC_OFFSET && utc == FLOOR + 17u);

    CHECK(tb710fu_rtc_offset_moved(&o, &saved));
    saved = o; saved.counter -= 5u;
    CHECK(!tb710fu_rtc_offset_moved(&o, &saved));
    saved.offset -= 1; CHECK(!tb710fu_rtc_offset_moved(&o, &saved));
    saved.offset -= 1; CHECK(tb710fu_rtc_offset_moved(&o, &saved));
    saved = o; saved.counter += 1u; CHECK(tb710fu_rtc_offset_moved(&o, &saved));

    tb710fu_rtc_record_pack(&o, rec);
    CHECK(tb710fu_rtc_record_unpack(rec, sizeof(rec), &back) && back.offset == o.offset &&
          back.counter == o.counter && back.valid);
    CHECK(!tb710fu_rtc_record_unpack(rec, sizeof(rec) - 1u, &back));
    CHECK(!tb710fu_rtc_record_unpack(rec, sizeof(rec) + 1u, &back));
    for (unsigned i = 0u; i < sizeof(rec); ++i) {
        rec[i] ^= 1u; CHECK(!tb710fu_rtc_record_unpack(rec, sizeof(rec), &back)); rec[i] ^= 1u;
    }
    memset(rec, 0, sizeof(rec));
    CHECK(!tb710fu_rtc_record_unpack(rec, sizeof(rec), &back));
}

/* timer/rtc: seconds each clock ran while mach_absolute_time stood still; awake: seconds it moved. */
static struct tb710fu_sleep_result sleep_case(uint64_t base, uint64_t timer, uint32_t rtc, uint64_t awake,
                                              uint32_t bv, uint32_t av)
{
    struct tb710fu_rtc_anchor b = {base, 1000u * HZ, 5000u, bv};
    struct tb710fu_rtc_anchor a = {base - timer * HZ, (1000u + awake) * HZ, 5000u + rtc, av};
    return tb710fu_rtc_sleep(&b, &a, HZ);
}

static void test_sleep(void)
{
    struct tb710fu_sleep_result r;
    const uint64_t bases[] = {0u, UINT64_MAX - 5u, UINT64_C(1) << 40};

    for (unsigned i = 0u; i < 3u; ++i) {
        r = sleep_case(bases[i], 12960u, 12961u, 0u, 1u, 1u);       /* both ran: counted once */
        CHECK(r.source == TB710FU_SLEEP_TIMER && r.ticks == 12960u * HZ);
        r = sleep_case(bases[i], 0u, 12960u, 0u, 1u, 1u);           /* timer stopped */
        CHECK(r.source == TB710FU_SLEEP_RTC && r.ticks == 12960u * HZ);
        r = sleep_case(bases[i], 570u, 0u, 0u, 1u, 0u);             /* no RTC after */
        CHECK(r.source == TB710FU_SLEEP_TIMER && r.ticks == 570u * HZ);
        r = sleep_case(bases[i], 570u, 0u, 0u, 0u, 1u);             /* no RTC before */
        CHECK(r.source == TB710FU_SLEEP_TIMER && r.ticks == 570u * HZ);
    }
    r = sleep_case(0u, 0u, 30u, 30u, 1u, 1u);                       /* absolute time never stopped */
    CHECK(r.ticks == 0u && r.source == TB710FU_SLEEP_TIMER);
    r = sleep_case(0u, 100u, 131u, 30u, 1u, 1u);                    /* partly awake */
    CHECK(r.ticks == 100u * HZ);
    r = sleep_case(0u, 1u, 0u, 0u, 1u, 1u);                         /* shorter than an RTC second */
    CHECK(r.ticks == HZ && r.source == TB710FU_SLEEP_TIMER);
    r = sleep_case(0u, 3600u, 5u, 0u, 1u, 1u);                      /* RTC stuck: keep the timer */
    CHECK(r.ticks == 3600u * HZ && r.source == TB710FU_SLEEP_TIMER);
    r = sleep_case(0u, 3600u, (uint32_t)-4000, 0u, 1u, 1u);         /* RTC reset */
    CHECK(r.ticks == 3600u * HZ && r.rtc_ticks == 0u);
    r = sleep_case(0u, (uint64_t)-50, 90u, 0u, 1u, 1u);             /* timer restarted from zero */
    CHECK(r.ticks == 90u * HZ && r.source == TB710FU_SLEEP_RTC);
    r = sleep_case(0u, (uint64_t)-50, 90u, 0u, 1u, 0u);             /* nothing usable */
    CHECK(r.ticks == 0u && r.source == TB710FU_SLEEP_NONE);
}

static void civil_is(uint64_t utc, unsigned y, unsigned mo, unsigned d, unsigned h, unsigned mi, unsigned s)
{
    struct tb710fu_rtc_civil c;

    tb710fu_rtc_civil(utc, &c);
    CHECK(c.year == y && c.month == mo && c.day == d && c.hour == h && c.minute == mi && c.second == s);
}

static void test_civil(void)
{
    civil_is(0u, 1970, 1, 1, 0, 0, 0);
    civil_is(FLOOR, 2025, 12, 25, 16, 49, 32);
    civil_is(1798761599u, 2026, 12, 31, 23, 59, 59);
    civil_is(1798761600u, 2027, 1, 1, 0, 0, 0);
    civil_is(1835395199u, 2028, 2, 28, 23, 59, 59);
    civil_is(1835395200u, 2028, 2, 29, 0, 0, 0);
    civil_is(1835481600u, 2028, 3, 1, 0, 0, 0);
    civil_is(4107542400u, 2100, 3, 1, 0, 0, 0);
}

int main(void)
{
    test_counter();
    test_epoch();
    test_sleep();
    test_civil();
    printf("%s rtc %u checks, %u failures\n", failures ? "FAIL" : "PASS", checks, failures);
    return failures ? 1 : 0;
}
