// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <sys/param.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <sys/systm.h>
#include <string.h>

#include "nw_abi.h"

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

static int tb710fu_wifi_scan_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    struct nw_scan_narrow_stats s;
    char text[208];
    uint32_t sent, done, held;
    nw_wifi_scan_narrow_stats_get(&s);
    nw_wifi_country_stats_get(&sent, &done, &held);
    snprintf(text, sizeof(text), "enabled=%d requested=%u scanned=%u narrow=%u full=%u missed=%u full_next=%u country=%u country_done=%u country_held=%u",
             nw_wifi_scan_narrow_get(), s.requested, s.scanned, s.narrow, s.full, s.missed, s.owed, sent, done, held);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_scan_narrow, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_scan_narrow_sysctl, "I", "Scan only the Wi-Fi channels macOS asks for while not connected");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_country_hold, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_country_hold_sysctl, "I", "Hold back the Wi-Fi firmware country scan after a wake");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_scan_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_scan_status_sysctl, "A", "Last requested and scanned Wi-Fi channel counts");
