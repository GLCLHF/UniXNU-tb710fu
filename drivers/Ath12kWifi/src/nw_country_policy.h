/* Decides when the firmware's own country scan (11d) may start.
 * ath12k starts one with the scans of an idle station. On the board, scans of
 * one to three channels take about 7 s; that this scan is the cause is assumed.
 * Calls come from the wireless worker with the wiphy locked, except done. */
#ifndef NW_COUNTRY_POLICY_H
#define NW_COUNTRY_POLICY_H
/* ath12k asks the firmware for the same period (ATH12K_SCAN_11D_INTERVAL). */
enum { NW_COUNTRY_PERIOD_MS = 600000, NW_COUNTRY_WAKE_HOLD_MS = 60000, NW_COUNTRY_WAKES_MAX = 8 };
struct nw_country_policy {
  uint64_t lead_ms, woke_ms, done_ms;   /* boot clock minus awake clock; awake clock; boot clock */
  uint32_t sent, done, held;
  uint8_t tracked, woke, wakes;         /* wakes: held in a row since the last start */
  uint8_t counted;                      /* this wake is in wakes */
};
/* now_ms stops during system sleep, boot_ms does not. */
static inline int nw_country_due(struct nw_country_policy *p, int enabled, uint64_t now_ms, uint64_t boot_ms) {
  const uint64_t lead = boot_ms > now_ms ? boot_ms - now_ms : 0;
  if (p->tracked && lead > p->lead_ms + 100) { p->woke = 1; p->woke_ms = now_ms; p->counted = 0; }
  p->tracked = 1; p->lead_ms = lead;
  if (!enabled || !p->sent) return 1;
  if (p->woke && now_ms - p->woke_ms < NW_COUNTRY_WAKE_HOLD_MS && (p->counted || p->wakes < NW_COUNTRY_WAKES_MAX)) {
    if (!p->counted) { p->counted = 1; p->wakes++; }
    p->held++; return 0;
  }
  /* Only an answer starts the period: a scan cut short by a join has none. */
  const uint64_t done_ms = __atomic_load_n(&p->done_ms, __ATOMIC_ACQUIRE);
  if (done_ms && boot_ms >= done_ms && boot_ms - done_ms < NW_COUNTRY_PERIOD_MS) { p->held++; return 0; }
  return 1;
}
static inline void nw_country_sent(struct nw_country_policy *p) { p->sent++; p->wakes = 0; }
/* From the firmware event path: no lock, no log. */
static inline void nw_country_done(struct nw_country_policy *p, uint64_t boot_ms) {
  __atomic_store_n(&p->done_ms, boot_ms, __ATOMIC_RELEASE); __atomic_add_fetch(&p->done, 1u, __ATOMIC_RELAXED);
}
#endif
