// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <string.h>

#include "nw_abi.h"

int tb710fu_wifi_sleep_keep_get(void);
void tb710fu_wifi_sleep_keep_set(int keep);
void tb710fu_wifi_sleep_stats_get(uint32_t out[4]);

/* 0 (default): every scan visits all channels. 1: menu scans visit the
 * channels macOS asked for while the supplicant is stopped, as after wake.
 * Takes effect with the next scan. */
static int tb710fu_wifi_scan_narrow_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int value = nw_wifi_scan_narrow_get();
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 0 && value != 1) return EINVAL;
    nw_wifi_scan_narrow_set(value);
    return 0;
}

/* 0 (default): every scan macOS asks for while not connected visits the channels
 * again. N: for N seconds after a full scan its results are the answer. */
static int tb710fu_wifi_scan_reuse_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int value = nw_wifi_scan_reuse_get();
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || value > 15) return EINVAL;
    nw_wifi_scan_reuse_set(value);
    return 0;
}

/* 0 (default): every scan of an unconnected station also starts the firmware's
 * country scan. 1: not in the first minute of scanning after a wake (8 wakes in
 * a row at most), nor within 10 minutes of its last answer. The first one after
 * boot always runs. */
static int tb710fu_wifi_country_hold_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int value = nw_wifi_country_hold_get();
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value != 0 && value != 1) return EINVAL;
    nw_wifi_country_hold_set(value);
    return 0;
}

/* 0 (default): the radio goes off at every system sleep. N: an established link
 * stays up, unless kern.tb710fu_sleep_deep is set, and is used again after at
 * most N minutes of sleep; after a longer one the station joins again. */
static int tb710fu_wifi_sleep_keep_sysctl SYSCTL_HANDLER_ARGS
{
    (void)arg1;
    (void)arg2;
    int value = tb710fu_wifi_sleep_keep_get();
    const int error = sysctl_handle_int(oidp, &value, 0, req);
    if (error || !req->newptr) return error;
    if (value < 0 || value > 1440) return EINVAL;
    tb710fu_wifi_sleep_keep_set(value);
    return 0;
}

/* The last four are what the firmware offers for a later, fuller version. */
static int tb710fu_wifi_sleep_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    uint32_t s[4];
    char text[160];
    tb710fu_wifi_sleep_stats_get(s);
    snprintf(text, sizeof(text), "minutes=%d kept=%u lost=%u slept_ms=%u wow=%u arp=%u gtk=%u keepalive=%u",
             tb710fu_wifi_sleep_keep_get(), s[0], s[1], s[2],
             s[3] & 1u, (s[3] >> 1) & 1u, (s[3] >> 2) & 1u, (s[3] >> 3) & 1u);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

static int tb710fu_wifi_scan_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    struct nw_scan_narrow_stats s;
    char text[240];
    uint32_t sent, done, held;
    nw_wifi_scan_narrow_stats_get(&s);
    nw_wifi_country_stats_get(&sent, &done, &held);
    snprintf(text, sizeof(text), "enabled=%d requested=%u scanned=%u narrow=%u full=%u missed=%u full_next=%u country=%u country_done=%u country_held=%u reused=%u",
             nw_wifi_scan_narrow_get(), s.requested, s.scanned, s.narrow, s.full, s.missed, s.owed, sent, done, held, nw_wifi_scan_reuse_count());
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_scan_narrow, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_scan_narrow_sysctl, "I", "Scan only the Wi-Fi channels macOS asks for while not connected");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_scan_reuse, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_scan_reuse_sysctl, "I", "Seconds a full Wi-Fi scan answers further scan requests while not connected");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_country_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_country_hold_sysctl, "I", "Hold back the Wi-Fi firmware country scan after a wake");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_sleep_keep, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_sleep_keep_sysctl, "I", "Minutes of system sleep an established Wi-Fi link is kept for, 0 for none");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_sleep_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_sleep_status_sysctl, "A", "Wi-Fi links kept through sleep and firmware sleep services");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_scan_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_scan_status_sysctl, "A", "Last requested and scanned Wi-Fi channel counts");
