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

static int tb710fu_wifi_scan_status_sysctl SYSCTL_HANDLER_ARGS
{
    (void)oidp;
    (void)arg1;
    (void)arg2;
    struct nw_scan_narrow_stats s;
    char text[160];
    nw_wifi_scan_narrow_stats_get(&s);
    snprintf(text, sizeof(text), "enabled=%d requested=%u scanned=%u narrow=%u full=%u missed=%u full_next=%u",
             nw_wifi_scan_narrow_get(), s.requested, s.scanned, s.narrow, s.full, s.missed, s.owed);
    return SYSCTL_OUT(req, text, strlen(text) + 1);
}

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_scan_narrow, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_scan_narrow_sysctl, "I", "Scan only the Wi-Fi channels macOS asks for while not connected");

SYSCTL_PROC(_kern, OID_AUTO, tb710fu_wifi_scan_status, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
    NULL, 0, tb710fu_wifi_scan_status_sysctl, "A", "Last requested and scanned Wi-Fi channel counts");
