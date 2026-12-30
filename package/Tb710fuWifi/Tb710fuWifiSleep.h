/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* What the wireless worker does with the association at system sleep.
 * Generations are odd from the sleep notice to the wake notice. Worker only. */
#ifndef TB710FU_WIFI_SLEEP_H
#define TB710FU_WIFI_SLEEP_H

#include <stdint.h>

struct tb710fu_wifi_sleep {
    uint32_t kept;          /* generation that keeps its link, 0 for none */
    uint32_t keeps, lost;   /* sleeps begun with the link kept; links lost in one or within 10 s of it */
};

enum tb710fu_wifi_sleep_action {
    kWifiSleepRun,          /* nothing to do: step the module */
    kWifiSleepKeep,         /* acknowledge the sleep, then step the module */
    kWifiSleepPark,         /* turn the radio off until the generation changes */
    kWifiSleepWoke,         /* awake again with the link never turned off here */
};

/* An old link may be missing a group key or be unknown to the access point. */
static inline int tb710fu_wifi_sleep_trusted(uint64_t slept_ms, int minutes)
{
    return minutes > 0 && slept_ms <= (uint64_t)minutes * 60000u;
}

/* allowed is only read for a new sleep, so a later change of the switch waits for the next one. */
static inline enum tb710fu_wifi_sleep_action
tb710fu_wifi_sleep_next(struct tb710fu_wifi_sleep *s, uint32_t generation, int allowed, int up)
{
    if (!(generation & 1u)) {
        if (!s->kept) return kWifiSleepRun;
        s->kept = 0;
        return kWifiSleepWoke;
    }
    if (s->kept == generation) {
        if (up) return kWifiSleepRun;
        s->kept = 0;
        s->lost++;
        return kWifiSleepPark;
    }
    s->kept = 0;
    if (!allowed || !up) return kWifiSleepPark;
    s->kept = generation;
    s->keeps++;
    return kWifiSleepKeep;
}

#endif
