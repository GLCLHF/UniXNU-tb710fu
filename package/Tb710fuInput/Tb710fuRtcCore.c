/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* See Tb710fuRtcCore.h for provenance and policy. */

#include "Tb710fuRtcCore.h"

#include <stddef.h>

#define RECORD_MAGIC   0x43545254u /* "TRTC" */
#define RECORD_VERSION 1u

/* rtc-pm8xxx.c pm8xxx_rtc_read_raw(): the counter is not latched, so the LSB is read again
 * and a lower value means a carry crossed the read. Holds for byte reads too: without an LSB
 * wrap the upper bytes cannot change. */
int tb710fu_rtc_read_counter(const struct tb710fu_spmi *spmi, int apid, uint32_t *counter)
{
    uint8_t control = 0u;
    int result;

    if (!counter) return TB710FU_RTC_ARGUMENT;
    result = tb710fu_spmi_read8(spmi, apid, TB710FU_RTC_CTRL, &control);
    if (result != 0) return result;
    if ((control & TB710FU_RTC_CTRL_ENABLE) == 0u) return TB710FU_RTC_STOPPED;

    for (unsigned attempt = 0u; attempt < TB710FU_RTC_TRIES; ++attempt) {
        uint8_t byte[4] = {0u, 0u, 0u, 0u};
        uint8_t again = 0u;

        for (unsigned i = 0u; i < 4u; ++i) {
            result = tb710fu_spmi_read8(spmi, apid, (uint8_t)(TB710FU_RTC_READ + i), &byte[i]);
            if (result != 0) return result;
        }
        result = tb710fu_spmi_read8(spmi, apid, TB710FU_RTC_READ, &again);
        if (result != 0) return result;
        if (again >= byte[0]) {
            *counter = (uint32_t)byte[0] | ((uint32_t)byte[1] << 8) |
                       ((uint32_t)byte[2] << 16) | ((uint32_t)byte[3] << 24);
            return TB710FU_RTC_OK;
        }
    }
    return TB710FU_RTC_UNSTABLE;
}

int tb710fu_rtc_plausible(uint64_t utc, uint64_t floor)
{
    const uint64_t low = floor ? floor : TB710FU_RTC_MIN_UTC;

    return utc >= low && utc - low <= TB710FU_RTC_SPAN;
}

enum tb710fu_rtc_source tb710fu_rtc_resolve(uint32_t counter, const struct tb710fu_rtc_offset *offset,
                                            uint64_t floor, uint64_t *utc)
{
    if (!utc) return TB710FU_RTC_FALLBACK;
    if (offset && offset->valid && counter >= offset->counter) {
        const int64_t sum = (int64_t)counter + offset->offset;

        if (sum > 0 && tb710fu_rtc_plausible((uint64_t)sum, floor)) {
            *utc = (uint64_t)sum;
            return TB710FU_RTC_OFFSET;
        }
    }
    if (tb710fu_rtc_plausible(counter, floor)) {
        *utc = counter;
        return TB710FU_RTC_RAW;
    }
    return TB710FU_RTC_FALLBACK;
}

int tb710fu_rtc_learn(uint32_t counter, uint64_t utc, uint64_t floor, struct tb710fu_rtc_offset *offset)
{
    if (!offset || !tb710fu_rtc_plausible(utc, floor)) return 0;
    offset->offset = (int64_t)utc - (int64_t)counter;
    offset->counter = counter;
    offset->valid = 1u;
    return 1;
}

int tb710fu_rtc_offset_moved(const struct tb710fu_rtc_offset *now, const struct tb710fu_rtc_offset *saved)
{
    int64_t delta;

    if (!now->valid) return 0;
    /* A counter below the saved one is a reset: the old record must go. */
    if (!saved->valid || now->counter < saved->counter) return 1;
    delta = now->offset - saved->offset;
    return delta >= TB710FU_RTC_SLACK || delta <= -TB710FU_RTC_SLACK;
}

static void put32(uint8_t *out, uint32_t value)
{
    for (unsigned i = 0u; i < 4u; ++i) out[i] = (uint8_t)(value >> (8u * i));
}

static uint32_t get32(const uint8_t *in)
{
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

static uint32_t fnv1a(const uint8_t *data, uint32_t bytes)
{
    uint32_t hash = 2166136261u;

    for (uint32_t i = 0u; i < bytes; ++i) hash = (hash ^ data[i]) * 16777619u;
    return hash;
}

void tb710fu_rtc_record_pack(const struct tb710fu_rtc_offset *offset, uint8_t out[TB710FU_RTC_RECORD_BYTES])
{
    const uint64_t bits = (uint64_t)offset->offset;

    put32(out, RECORD_MAGIC);
    put32(out + 4, RECORD_VERSION);
    put32(out + 8, (uint32_t)bits);
    put32(out + 12, (uint32_t)(bits >> 32));
    put32(out + 16, offset->counter);
    put32(out + 20, 0u);
    put32(out + 24, 0u);
    put32(out + 28, fnv1a(out, 28u));
}

int tb710fu_rtc_record_unpack(const uint8_t *in, uint32_t bytes, struct tb710fu_rtc_offset *offset)
{
    if (!in || !offset || bytes != TB710FU_RTC_RECORD_BYTES || get32(in) != RECORD_MAGIC ||
        get32(in + 4) != RECORD_VERSION || get32(in + 28) != fnv1a(in, 28u))
        return 0;
    offset->offset = (int64_t)((uint64_t)get32(in + 8) | ((uint64_t)get32(in + 12) << 32));
    offset->counter = get32(in + 16);
    offset->valid = 1u;
    return 1;
}

struct tb710fu_sleep_result tb710fu_rtc_sleep(const struct tb710fu_rtc_anchor *before,
                                              const struct tb710fu_rtc_anchor *after,
                                              uint64_t ticks_per_second)
{
    struct tb710fu_sleep_result out = {0u, 0u, 0u, TB710FU_SLEEP_NONE};
    int timer = 0;
    int rtc = 0;

    if (!before || !after || ticks_per_second == 0u || after->abstime < before->abstime) return out;
    const uint64_t limit = TB710FU_RTC_MAX_SLEEP * ticks_per_second;

    /* The base wraps through zero, so only the difference is meaningful. A counter that
     * restarted during the sleep gives a "negative" one, far above the limit. */
    const uint64_t timer_ticks = before->base - after->base;
    if (timer_ticks <= limit) {
        timer = 1;
        out.timer_ticks = timer_ticks;
    }
    if (before->counter_valid && after->counter_valid && after->counter >= before->counter &&
        after->counter - before->counter <= TB710FU_RTC_MAX_SLEEP) {
        const uint64_t real = (uint64_t)(after->counter - before->counter) * ticks_per_second;
        const uint64_t awake = after->abstime - before->abstime;

        rtc = 1;
        out.rtc_ticks = real > awake ? real - awake : 0u;
    }

    if (timer && rtc) {
        /* Two seconds of quantisation plus 0.1 % for the two crystals. */
        const uint64_t slack = 2u * ticks_per_second + out.timer_ticks / 1000u;

        out.source = out.rtc_ticks > out.timer_ticks + slack ? TB710FU_SLEEP_RTC
                                                             : TB710FU_SLEEP_TIMER;
    } else if (timer) {
        out.source = TB710FU_SLEEP_TIMER;
    } else if (rtc) {
        out.source = TB710FU_SLEEP_RTC;
    }
    out.ticks = out.source == TB710FU_SLEEP_TIMER ? out.timer_ticks
              : out.source == TB710FU_SLEEP_RTC ? out.rtc_ticks : 0u;
    return out;
}

void tb710fu_rtc_civil(uint64_t utc, struct tb710fu_rtc_civil *out)
{
    const uint64_t days = utc / 86400u + 719468u;
    const uint32_t rest = (uint32_t)(utc % 86400u);
    const uint64_t era = days / 146097u;
    const uint32_t doe = (uint32_t)(days - era * 146097u);
    const uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
    const uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
    const uint32_t mp = (5u * doy + 2u) / 153u;

    out->day = doy - (153u * mp + 2u) / 5u + 1u;
    out->month = mp < 10u ? mp + 3u : mp - 9u;
    out->year = yoe + (uint32_t)era * 400u + (out->month <= 2u ? 1u : 0u);
    out->hour = rest / 3600u;
    out->minute = (rest / 60u) % 60u;
    out->second = rest % 60u;
}
