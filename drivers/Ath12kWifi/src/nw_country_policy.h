/* Decides when the firmware's own country scan (11d) may start.
 * ath12k starts one with every scan of an idle station, and the firmware
 * finishes it first: about 6.8 s before the requested channels on the board.
 * All calls are made on the wireless worker with the wiphy locked. */
#ifndef NW_COUNTRY_POLICY_H
#define NW_COUNTRY_POLICY_H
/* ath12k asks the firmware for the same period (ATH12K_SCAN_11D_INTERVAL). */
enum { NW_COUNTRY_PERIOD_MS = 600000, NW_COUNTRY_WAKE_HOLD_MS = 60000 };
struct nw_country_policy {
  uint64_t lead_ms, woke_ms, sent_ms;   /* boot clock minus awake clock; awake clock; boot clock */
  uint32_t sent, held;
  uint8_t tracked, woke;
};
/* now_ms stops during system sleep, boot_ms does not. */
static inline int nw_country_due(struct nw_country_policy *p, int enabled, uint64_t now_ms, uint64_t boot_ms) {
  const uint64_t lead = boot_ms > now_ms ? boot_ms - now_ms : 0;
  if (p->tracked && lead > p->lead_ms + 100) { p->woke = 1; p->woke_ms = now_ms; }
  p->tracked = 1; p->lead_ms = lead;
  if (!enabled || !p->sent) return 1;
  if ((p->woke && now_ms - p->woke_ms < NW_COUNTRY_WAKE_HOLD_MS) || boot_ms - p->sent_ms < NW_COUNTRY_PERIOD_MS) {
    p->held++; return 0;
  }
  return 1;
}
static inline void nw_country_sent(struct nw_country_policy *p, uint64_t boot_ms) { p->sent++; p->sent_ms = boot_ms; }
#endif
