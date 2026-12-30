/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdio.h>
#include "Tb710fuWifiSleep.h"

static struct tb710fu_wifi_sleep s;
static int failed;
#define EXPECT(g, allowed, up, want) do { \
    const int got = tb710fu_wifi_sleep_next(&s, g, allowed, up); \
    if (got != (want)) { printf("FAIL line %d: %d, not %d\n", __LINE__, got, want); failed = 1; } } while (0)

int main(void)
{
    /* Switch off: awake runs, every sleep parks, the wake needs nothing more. */
    EXPECT(0, 0, 1, kWifiSleepRun);
    EXPECT(1, 0, 1, kWifiSleepPark);
    EXPECT(2, 0, 0, kWifiSleepRun);
    /* Kept: acknowledged once, then stepped; the switch is not read again. */
    EXPECT(3, 1, 1, kWifiSleepKeep);
    EXPECT(3, 0, 1, kWifiSleepRun);
    EXPECT(4, 0, 1, kWifiSleepWoke);
    EXPECT(4, 1, 1, kWifiSleepRun);
    /* Not connected: parked as before. */
    EXPECT(5, 1, 0, kWifiSleepPark);
    EXPECT(6, 1, 0, kWifiSleepRun);
    /* Lost while still asleep: parked, and the wake is an ordinary one. */
    EXPECT(7, 1, 1, kWifiSleepKeep);
    EXPECT(7, 1, 0, kWifiSleepPark);
    EXPECT(8, 1, 0, kWifiSleepRun);
    /* A wake and a new sleep before the worker ran: decided and acknowledged again. */
    EXPECT(9, 1, 1, kWifiSleepKeep);
    EXPECT(11, 1, 1, kWifiSleepKeep);
    EXPECT(13, 0, 1, kWifiSleepPark);
    EXPECT(14, 0, 1, kWifiSleepRun);
    /* The counter wraps. */
    EXPECT(0xffffffffu, 1, 1, kWifiSleepKeep);
    EXPECT(0, 1, 1, kWifiSleepWoke);
    if (!tb710fu_wifi_sleep_trusted(600000, 10) || tb710fu_wifi_sleep_trusted(600001, 10) ||
        tb710fu_wifi_sleep_trusted(0, 0) || !tb710fu_wifi_sleep_trusted(86400000, 1440)) { puts("FAIL trusted"); failed = 1; }
    if (s.keeps != 5 || s.lost != 1) { printf("FAIL counts %u %u\n", s.keeps, s.lost); failed = 1; }
    if (!failed) puts("PASS: sleep with the switch off, link kept, lost, not connected, missed wake and wrap");
    return failed;
}
