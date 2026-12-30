/* Decides when a menu scan may visit only the channels macOS asked for.
 * The request leaves for the supplicant with a one-time marker as its SSID.
 * Only the scan that brings that marker back is narrowed, so scans the
 * supplicant starts itself never are. The marker is never transmitted.
 * All calls are made under the caller's lock. */
#ifndef NW_SCAN_NARROW_H
#define NW_SCAN_NARROW_H
#include "nw_abi.h"

#define NW_SCAN_MARKER "\0nw-scan-narrow/1\0\xffunixnu"
enum { NW_SCAN_MARKER_BYTES = 32, NW_SCAN_MARKER_PREFIX = 24 };
_Static_assert(sizeof(NW_SCAN_MARKER) >= NW_SCAN_MARKER_PREFIX, "scan marker prefix");
/* A full scan must still fit behind a limited one. 10.8 s for 40 channels
 * was measured on the board and holds until a full scan has been timed. */
enum { NW_SCAN_DEADLINE_MS = 12000, NW_SCAN_MARGIN_MS = 200, NW_SCAN_FULL_MS = 10800, NW_SCAN_FULL_CHANNELS = 40 };
enum nw_scan_verdict { NW_SCAN_FINISHED, NW_SCAN_FOLLOW_UP };

struct nw_scan_narrow {
  struct nw_scan_want want;                 /* the armed or running request */
  uint16_t on_air[NW_WIFI_MAX_CHANNELS];    /* channels of the running narrow scan */
  uint64_t sequence;
  uint32_t on_air_count, requested, scanned, narrow, full, missed;
  uint32_t full_ms, full_channels;          /* the last timed full scan */
  int enabled;
  uint8_t armed, running, complete, widen, full_owed;
  uint8_t missed_wake;                      /* no more limited scans until the radio goes off */
};

static inline void nw_scan_narrow_disarm(struct nw_scan_narrow *n) { n->armed = 0; }
/* The driver refused the scan of the pending request: the next one is full. */
static inline void nw_scan_narrow_refused(struct nw_scan_narrow *n) { n->armed = 0; if (n->enabled) n->full_owed = 1; }
static inline void nw_scan_narrow_radio_off(struct nw_scan_narrow *n) { n->armed = n->running = n->missed_wake = 0; }
/* How late after the request a full scan can start and meet the deadline. */
static inline uint32_t nw_scan_narrow_latest(const struct nw_scan_narrow *n) {
  const uint32_t need = (n->full_ms ? n->full_ms : NW_SCAN_FULL_MS) + NW_SCAN_MARGIN_MS;
  return need < NW_SCAN_DEADLINE_MS ? NW_SCAN_DEADLINE_MS - need : 0;
}
/* A named network may be missed, so its list must leave room for a full scan.
 * Any network answers a list without names. */
static inline int nw_scan_narrow_fits(const struct nw_scan_narrow *n, const struct nw_scan_want *want, uint64_t elapsed_ms) {
  const uint32_t full = n->full_ms ? n->full_ms : NW_SCAN_FULL_MS, of = n->full_ms ? n->full_channels : NW_SCAN_FULL_CHANNELS;
  return !want->names || elapsed_ms + (uint64_t)full * want->channels / of <= nw_scan_narrow_latest(n);
}

static inline int nw_scan_narrow_marker(const uint8_t *ssid, size_t length) {
  return ssid && length == NW_SCAN_MARKER_BYTES && !memcmp(ssid, NW_SCAN_MARKER, NW_SCAN_MARKER_PREFIX);
}
/* idle: neither connected nor joining. Returns 1 and the marker to send. */
static inline int nw_scan_narrow_arm(struct nw_scan_narrow *n, const struct nw_scan_want *want,
                                     int idle, uint8_t marker[NW_SCAN_MARKER_BYTES]) {
  n->armed = 0;
  n->requested = want ? want->requested : 0;
  if (!n->enabled || !idle || n->full_owed || n->missed_wake || !want || !want->channels ||
      want->channels > NW_WIFI_MAX_CHANNELS || want->names > NW_SCAN_NAMES_MAX ||
      !nw_scan_narrow_fits(n, want, 0)) return 0;
  n->want = *want; n->widen = 0; n->armed = 1; n->sequence++;
  memcpy(marker, NW_SCAN_MARKER, NW_SCAN_MARKER_PREFIX);
  memcpy(marker + NW_SCAN_MARKER_PREFIX, &n->sequence, sizeof(n->sequence));
  return 1;
}
/* Consume a marker. An old one, or a changed situation, means a full scan:
 * out then has no channels, but still the names to probe for. */
static inline int nw_scan_narrow_plan(struct nw_scan_narrow *n, const uint8_t *marker, int idle,
                                      uint64_t elapsed_ms, struct nw_scan_want *out) {
  const int match = n->armed && !memcmp(marker + NW_SCAN_MARKER_PREFIX, &n->sequence, sizeof(n->sequence));
  *out = n->want;
  if (match) n->armed = 0;
  if (match && n->enabled && idle && !n->widen && nw_scan_narrow_fits(n, &n->want, elapsed_ms)) return 1;
  out->channels = 0;
  return 0;
}
/* Every scan that starts replaces the previous one. mhz is only read for a
 * narrow scan; complete says that all usable channels are visited. */
static inline void nw_scan_narrow_begin(struct nw_scan_narrow *n, int narrow, int complete,
                                        const uint16_t *mhz, unsigned count) {
  n->running = narrow && count && count <= NW_WIFI_MAX_CHANNELS;
  n->complete = !!complete; n->scanned = count;
  n->on_air_count = n->running ? count : 0;
  if (n->running) { memcpy(n->on_air, mhz, count * sizeof(*mhz)); n->narrow++; }
  else n->full++;
}
static inline int nw_scan_narrow_visited(const struct nw_scan_narrow *n, uint32_t mhz) {
  if (!n->running) return 1;
  for (unsigned i = 0; i < n->on_air_count; i++) if (n->on_air[i] == mhz) return 1;
  return 0;
}
/* Without names any network is an answer; otherwise one of the names is. */
static inline int nw_scan_narrow_wanted(const struct nw_scan_narrow *n, const uint8_t *ssid, size_t length) {
  if (!n->want.names) return 1;
  for (unsigned i = 0; i < n->want.names; i++)
    if (length && n->want.name[i].length == length && !memcmp(n->want.name[i].bytes, ssid, length)) return 1;
  return 0;
}
/* A second request shares the pending answer. Widen it unless it is covered,
 * and probe for its names too if the scan has not left yet. */
static inline void nw_scan_narrow_share(struct nw_scan_narrow *n, const struct nw_scan_want *want) {
  if (!n->armed && !n->running) return;
  int covered = want && want->channels;
  for (unsigned i = 0; covered && i < want->channels; i++) {
    unsigned j = 0;
    while (j < n->want.channels && n->want.mhz[j] != want->mhz[i]) j++;
    covered = j < n->want.channels;
  }
  for (unsigned i = 0; covered && i < want->names; i++)
    covered = n->want.names && nw_scan_narrow_wanted(n, want->name[i].bytes, want->name[i].length);
  if (covered) return;
  n->widen = 1;
  for (unsigned i = 0; want && i < want->names && n->want.names < NW_SCAN_NAMES_MAX; i++)
    if (!n->want.names || !nw_scan_narrow_wanted(n, want->name[i].bytes, want->name[i].length))
      n->want.name[n->want.names++] = want->name[i];
}
/* idle: the request still waits and nothing else has been queued. took_ms is
 * the length of the scan, 0 if it is not to be used as a measurement. */
static inline enum nw_scan_verdict nw_scan_narrow_finish(struct nw_scan_narrow *n, int ok, int found,
                                                         int idle, uint64_t elapsed_ms, uint32_t took_ms) {
  const int narrow = n->running;
  n->armed = n->running = 0; n->on_air_count = 0;
  if (!narrow) {
    if (ok && n->complete) {
      n->full_owed = 0;
      if (took_ms && n->scanned) { n->full_ms = took_ms; n->full_channels = n->scanned; }
    }
    return NW_SCAN_FINISHED;
  }
  if (ok && found && !n->widen) return NW_SCAN_FINISHED;
  n->full_owed = 1;
  if (!ok || !found) { n->missed++; n->missed_wake = 1; }
  return ok && idle && elapsed_ms <= nw_scan_narrow_latest(n) ? NW_SCAN_FOLLOW_UP : NW_SCAN_FINISHED;
}
#endif
