/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* PMK8550 RTC: counter read, epoch policy and sleep measurement, no kernel dependencies.
 *
 * Registers: pmk8350_regs in Linux drivers/rtc/rtc-pm8xxx.c (ctrl 0x6146, read 0x6148) on
 * rtc@6100 of pmk8550.dtsi, SID 0, so PPID 0x061. Only reads are issued.
 * The civil conversion comes from Tb710fuPlatformServices/Tb710fuRtcTime.c (49e0c5f).
 */
#ifndef TB710FU_RTC_CORE_H
#define TB710FU_RTC_CORE_H

#include <stdint.h>

#include "Tb710fuSpmi.h"

#define TB710FU_RTC_PPID          0x061u
#define TB710FU_RTC_CTRL          0x46u
#define TB710FU_RTC_CTRL_ENABLE   0x80u
#define TB710FU_RTC_READ          0x48u
#define TB710FU_RTC_TRIES         3u

/* Lower bound when the kernel's build date is unknown: 2026-01-01T00:00:00Z. */
#define TB710FU_RTC_MIN_UTC       UINT64_C(1767225600)
/* A time further than this past the lower bound is refused. */
#define TB710FU_RTC_SPAN          (UINT64_C(3653) * 86400u)
/* A longer sleep is taken for a counter reset. */
#define TB710FU_RTC_MAX_SLEEP     (UINT64_C(400) * 86400u)
/* An offset closer than this to the saved one is not rewritten. */
#define TB710FU_RTC_SLACK         2

enum tb710fu_rtc_error {
    TB710FU_RTC_OK = 0,
    TB710FU_RTC_TIMEOUT = 1,     /* 1..4 are the Tb710fuSpmi.h read results */
    TB710FU_RTC_BUS = 2,
    TB710FU_RTC_ABSENT = 3,
    TB710FU_RTC_ARGUMENT = 4,
    TB710FU_RTC_STOPPED = 5,     /* enable bit clear */
    TB710FU_RTC_UNSTABLE = 6,    /* a carry crossed every attempt */
    TB710FU_RTC_NO_MAP = 7,
    TB710FU_RTC_LAYOUT = 8,      /* not a v7 arbiter */
    TB710FU_RTC_OFF = 9          /* tb710fu-rtc=0 or not started */
};

enum tb710fu_rtc_source {
    TB710FU_RTC_FALLBACK = 0,
    TB710FU_RTC_RAW = 1,
    TB710FU_RTC_OFFSET = 2
};

/* UTC = counter + offset. `counter` is the reading the offset was learned at; a lower
 * reading later means the counter was reset and the offset no longer applies. */
struct tb710fu_rtc_offset {
    int64_t offset;
    uint32_t counter;
    uint32_t valid;
};

int tb710fu_rtc_read_counter(const struct tb710fu_spmi *spmi, int apid, uint32_t *counter);

int tb710fu_rtc_plausible(uint64_t utc, uint64_t floor);
enum tb710fu_rtc_source tb710fu_rtc_resolve(uint32_t counter, const struct tb710fu_rtc_offset *offset,
                                            uint64_t floor, uint64_t *utc);
/* 1 when `utc` was accepted into `offset`. */
int tb710fu_rtc_learn(uint32_t counter, uint64_t utc, uint64_t floor, struct tb710fu_rtc_offset *offset);
int tb710fu_rtc_offset_moved(const struct tb710fu_rtc_offset *now, const struct tb710fu_rtc_offset *saved);

#define TB710FU_RTC_RECORD_BYTES 32u
void tb710fu_rtc_record_pack(const struct tb710fu_rtc_offset *offset, uint8_t out[TB710FU_RTC_RECORD_BYTES]);
int tb710fu_rtc_record_unpack(const uint8_t *in, uint32_t bytes, struct tb710fu_rtc_offset *offset);

/* One side of a sleep. `base` is XNU's rtclock base (mach_absolute_time - hardware counter):
 * XNU lowers it on wake by the ticks the counter ran while mach_absolute_time stood still. */
struct tb710fu_rtc_anchor {
    uint64_t base;
    uint64_t abstime;
    uint32_t counter;
    uint32_t counter_valid;
};

enum tb710fu_sleep_source {
    TB710FU_SLEEP_NONE = 0,
    TB710FU_SLEEP_TIMER = 1,
    TB710FU_SLEEP_RTC = 2
};

struct tb710fu_sleep_result {
    uint64_t ticks;        /* to add to the calendar */
    uint64_t timer_ticks;  /* by the generic timer, 0 when unusable */
    uint64_t rtc_ticks;    /* by the RTC, 0 when unusable */
    enum tb710fu_sleep_source source;
};

/* Time slept, net of what mach_absolute_time already counted. The generic timer is precise and
 * can stop but not run fast, so the RTC (one second resolution) wins only when it shows more. */
struct tb710fu_sleep_result tb710fu_rtc_sleep(const struct tb710fu_rtc_anchor *before,
                                              const struct tb710fu_rtc_anchor *after,
                                              uint64_t ticks_per_second);

struct tb710fu_rtc_civil {
    uint32_t year, month, day, hour, minute, second;
};
void tb710fu_rtc_civil(uint64_t utc, struct tb710fu_rtc_civil *out);

#endif /* TB710FU_RTC_CORE_H */
