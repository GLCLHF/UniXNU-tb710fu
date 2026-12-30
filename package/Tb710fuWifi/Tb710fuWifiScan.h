/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Channel list of the Apple80211 scan requests 10 and 86.
 * Offsets are those written by IO80211 26C91 (Apple80211Scan). The idea of
 * honouring the list is from limingerf/UniXNU-tb710fu@8e8078a. */
#ifndef TB710FU_WIFI_SCAN_H
#define TB710FU_WIFI_SCAN_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "nw_abi.h"

enum {
    kScanSingleBytes = 0x1598, kScanMultipleBytes = 0x14e8,
    kScanSingleName = 0x10, kScanSingleCount = 0x44,
    kScanMultipleNames = 0x08, kScanMultipleCount = 0x210,
    kScanChannelMax = 400, kScanChannelBytes = 12, kScanNameBytes = 40,
    kScanFlag2GHz = 0x8, kScanFlag5GHz = 0x10, kScanFlag6GHz = 0x2000,
};

static inline uint32_t tb710fu_scan_u32(const uint8_t *p)
{
    uint32_t v;
    memcpy(&v, p, sizeof(v));
    return v;
}

/* 0: not a plausible 2.4 or 5 GHz entry. */
static inline uint16_t tb710fu_scan_mhz(const uint8_t *entry)
{
    const uint32_t channel = tb710fu_scan_u32(entry + 4);
    const uint32_t band = tb710fu_scan_u32(entry + 8) & (kScanFlag2GHz | kScanFlag5GHz | kScanFlag6GHz);
    if (tb710fu_scan_u32(entry) != 1) return 0;
    if (band == kScanFlag2GHz && channel >= 1 && channel <= 14)
        return (uint16_t)(channel == 14 ? 2484 : 2407 + 5 * channel);
    if (band == kScanFlag5GHz && channel >= 36 && channel <= 177) return (uint16_t)(5000 + 5 * channel);
    return 0;
}

static inline int tb710fu_scan_add_name(struct nw_scan_want *out, uint32_t length, const uint8_t *bytes)
{
    if (length > 32) return 0;
    if (!length) return 1; /* The wildcard slot; the driver always adds its own. */
    if (out->names == NW_SCAN_NAMES_MAX) return 0;
    out->name[out->names].length = (uint8_t)length;
    memcpy(out->name[out->names++].bytes, bytes, length);
    return 1;
}

/* Returns 1 with a complete list, or 0 for a full scan. One bad entry rejects
 * the whole request: a partly understood list could hide the wanted channel. */
static inline int tb710fu_scan_parse(const uint8_t *req, size_t bytes, int multiple, struct nw_scan_want *out)
{
    memset(out, 0, sizeof(*out));
    if (!req || bytes != (size_t)(multiple ? kScanMultipleBytes : kScanSingleBytes)) return 0;
    const size_t at = multiple ? kScanMultipleCount : kScanSingleCount;
    const uint32_t count = tb710fu_scan_u32(req + at);
    out->requested = count;
    if (tb710fu_scan_u32(req) != 1 || !count || count > kScanChannelMax) return 0;
    if (multiple) {
        const uint32_t names = tb710fu_scan_u32(req + kScanMultipleNames);
        if (names > NW_SCAN_NAMES_MAX) goto full;
        for (uint32_t i = 0; i < names; i++) {
            const uint8_t *name = req + kScanMultipleNames + 4 + i * kScanNameBytes;
            if (!tb710fu_scan_add_name(out, tb710fu_scan_u32(name + 4), name + 8)) goto full;
        }
    } else if (!tb710fu_scan_add_name(out, tb710fu_scan_u32(req + kScanSingleName), req + kScanSingleName + 4)) {
        goto full;
    }
    for (uint32_t i = 0; i < count; i++) {
        const uint16_t mhz = tb710fu_scan_mhz(req + at + 4 + i * kScanChannelBytes);
        uint32_t j = 0;
        if (!mhz) goto full;
        while (j < out->channels && out->mhz[j] != mhz) j++;
        if (j < out->channels) continue;
        if (j == NW_WIFI_MAX_CHANNELS) goto full;
        out->mhz[out->channels++] = mhz;
    }
    return 1;
full:
    out->channels = out->names = 0;
    return 0;
}

#endif
