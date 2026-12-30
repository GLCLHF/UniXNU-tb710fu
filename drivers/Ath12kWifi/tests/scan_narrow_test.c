/* Decision logic of narrowed menu scans, without a radio. */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "../src/nw_scan_narrow.h"

static struct nw_scan_narrow n;
static struct nw_scan_want out;
static uint8_t marker[32], old[32];

static struct nw_scan_want want(const char *name, unsigned count, const uint16_t *mhz) {
  struct nw_scan_want w; memset(&w, 0, sizeof(w));
  w.requested = w.channels = count; memcpy(w.mhz, mhz, count * sizeof(*mhz));
  if (name) { w.names = 1; w.name[0].length = strlen(name); memcpy(w.name[0].bytes, name, strlen(name)); }
  return w;
}
static void reset(void) { memset(&n, 0, sizeof(n)); n.enabled = 1; }

int main(void) {
  static const uint16_t dfs[] = { 5320 }, three[] = { 2412, 2437, 2462 };
  const struct nw_scan_want home = want("moshare", 1, dfs), place = want(NULL, 3, three);
  struct nw_scan_want empty; memset(&empty, 0, sizeof(empty));

  /* The answer to the request is narrowed once. */
  reset(); assert(nw_scan_narrow_arm(&n, &home, 1, marker) && nw_scan_narrow_marker(marker, 32));
  assert(!nw_scan_narrow_marker((const uint8_t *)"moshare", 7) && !nw_scan_narrow_marker(NULL, 0));
  assert(nw_scan_narrow_plan(&n, marker, 1, &out) && out.channels == 1 && out.mhz[0] == 5320 && out.names == 1);
  assert(!nw_scan_narrow_plan(&n, marker, 1, &out) && !out.channels && out.names == 1);
  nw_scan_narrow_begin(&n, 1, 0, dfs, 1);
  assert(nw_scan_narrow_visited(&n, 5320) && !nw_scan_narrow_visited(&n, 5180));
  assert(nw_scan_narrow_wanted(&n, (const uint8_t *)"moshare", 7) && !nw_scan_narrow_wanted(&n, (const uint8_t *)"", 0));
  assert(!nw_scan_narrow_wanted(&n, (const uint8_t *)"moshar", 6));
  assert(nw_scan_narrow_finish(&n, 1, 1, 1, 300) == NW_SCAN_FINISHED && !n.full_owed && n.narrow == 1 && !n.missed);
  assert(n.requested == 1 && n.scanned == 1);

  /* A stale list: the marker of an earlier request never selects a later list. */
  reset(); assert(nw_scan_narrow_arm(&n, &home, 1, old)); assert(nw_scan_narrow_arm(&n, &place, 1, marker));
  assert(!nw_scan_narrow_plan(&n, old, 1, &out) && n.armed);
  assert(nw_scan_narrow_plan(&n, marker, 1, &out) && out.channels == 3 && !out.names);
  assert(nw_scan_narrow_arm(&n, &home, 1, marker)); nw_scan_narrow_disarm(&n);
  assert(!nw_scan_narrow_plan(&n, marker, 1, &out));

  /* A supplicant scan in between ends the request; the late answer is full. */
  reset(); assert(nw_scan_narrow_arm(&n, &home, 1, marker));
  nw_scan_narrow_begin(&n, 0, 1, NULL, 40); assert(!n.running && nw_scan_narrow_visited(&n, 5180));
  assert(nw_scan_narrow_finish(&n, 1, 0, 1, 100) == NW_SCAN_FINISHED && !n.full_owed);
  assert(!nw_scan_narrow_plan(&n, marker, 1, &out));

  /* Connected, joining, switched off, or without a usable list: full. */
  reset(); assert(!nw_scan_narrow_arm(&n, &home, 0, marker) && !n.armed && n.requested == 1);
  assert(!nw_scan_narrow_arm(&n, &empty, 1, marker) && !nw_scan_narrow_arm(&n, NULL, 1, marker));
  struct nw_scan_want big = home; big.channels = NW_WIFI_MAX_CHANNELS + 1;
  assert(!nw_scan_narrow_arm(&n, &big, 1, marker));
  assert(nw_scan_narrow_arm(&n, &home, 1, marker) && !nw_scan_narrow_plan(&n, marker, 0, &out) && !n.armed);
  assert(nw_scan_narrow_arm(&n, &home, 1, marker)); n.enabled = 0;
  assert(!nw_scan_narrow_plan(&n, marker, 1, &out) && !nw_scan_narrow_arm(&n, &home, 1, marker));

  /* Nothing found: a full scan at once, and it stays owed until one ends well. */
  reset(); assert(nw_scan_narrow_arm(&n, &home, 1, marker) && nw_scan_narrow_plan(&n, marker, 1, &out));
  nw_scan_narrow_begin(&n, 1, 0, dfs, 1);
  assert(nw_scan_narrow_finish(&n, 1, 0, 1, NW_SCAN_FOLLOW_UP_MS) == NW_SCAN_FOLLOW_UP && n.full_owed && n.missed == 1);
  assert(!nw_scan_narrow_arm(&n, &home, 1, marker));
  nw_scan_narrow_begin(&n, 0, 1, NULL, 40); nw_scan_narrow_finish(&n, 0, 0, 1, 900); assert(n.full_owed);
  nw_scan_narrow_begin(&n, 0, 0, NULL, 1); nw_scan_narrow_finish(&n, 1, 1, 1, 900); assert(n.full_owed); /* join hint */
  nw_scan_narrow_begin(&n, 0, 1, NULL, 40); nw_scan_narrow_finish(&n, 1, 1, 1, 900); assert(!n.full_owed);
  assert(nw_scan_narrow_arm(&n, &home, 1, marker));

  /* Too late, aborted or superseded: no follow-up, but the next one is full. */
  for (unsigned i = 0; i < 3; i++) {
    reset(); nw_scan_narrow_begin(&n, 1, 0, dfs, 1);
    assert(nw_scan_narrow_finish(&n, i != 1, 0, i != 2, i ? 100 : NW_SCAN_FOLLOW_UP_MS + 1) == NW_SCAN_FINISHED);
    assert(n.full_owed && !nw_scan_narrow_arm(&n, &home, 1, marker));
  }

  /* A second request may share the answer only if it is covered. */
  reset(); assert(nw_scan_narrow_arm(&n, &home, 1, marker)); nw_scan_narrow_share(&n, &home); assert(!n.widen);
  nw_scan_narrow_share(&n, &place); assert(n.widen && !nw_scan_narrow_plan(&n, marker, 1, &out));
  assert(nw_scan_narrow_arm(&n, &place, 1, marker) && !n.widen && nw_scan_narrow_plan(&n, marker, 1, &out));
  nw_scan_narrow_share(&n, &home); assert(!n.widen); /* already consumed */
  assert(nw_scan_narrow_arm(&n, &place, 1, marker)); nw_scan_narrow_share(&n, &home); nw_scan_narrow_share(&n, &home);
  assert(!nw_scan_narrow_plan(&n, marker, 1, &out) && out.names == 1 && !memcmp(out.name[0].bytes, "moshare", 7));
  assert(nw_scan_narrow_arm(&n, &place, 1, marker) && nw_scan_narrow_plan(&n, marker, 1, &out));
  nw_scan_narrow_begin(&n, 1, 0, three, 3); nw_scan_narrow_share(&n, NULL); assert(n.widen);
  assert(nw_scan_narrow_finish(&n, 1, 1, 1, 100) == NW_SCAN_FOLLOW_UP);
  reset(); nw_scan_narrow_share(&n, &home); assert(!n.widen);
  puts("PASS: narrow scan marker, stale list, supplicant scan, connected, switch, fallback and shared requests");
  return 0;
}
