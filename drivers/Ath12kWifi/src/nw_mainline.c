/* Board requests/status and Ethernet ownership. Wireless state is exclusively
 * cfg80211/mac80211; password authentication is exclusively wpa_supplicant. */
#include "lx_pci.h"
#include <net/mac80211.h>
#include <net/regulatory.h>
#include "cfg80211/core.h"
#include "nw_mainline.h"
#include "nw_cfg80211_control.h"
#include "nw_scan_policy.h"
#include "nw_bss_policy.h"
#include "nw_events.h"
#include "nw_scan_narrow.h"

#define UI_BSS_MAX 128
static spinlock_t boundary_lock;
static struct nw_wifi_status status;
static struct nw_bss_info *bsses;
static unsigned bss_count, rx_drops;
static u64 bss_snapshot_ms;
/* Same lifetime as IEEE80211_SCAN_RESULT_EXPIRE in the pinned cfg80211. */
#define JOIN_HINT_MAX_AGE_MS 30000u
struct ui_request { u64 hint_until; unsigned operation, frequency; u8 ssid[32], ssid_length, bssid[6], has_bssid; char password[64]; u8 password_length, enabled; };
static struct ui_request ui;
static struct { bool pending, enabled, transition, applied; unsigned revision; } radio;
static u64 scan_deadline, refused_ms;
static bool refused_once;
#define REFUSED_INTERVAL_MS 1000u
/* Only non-cached menu requests may trigger an associated scan. Give a new
 * link time to finish address setup, and bound retries even after an abort. */
#define MENU_SCAN_SETTLE_MS 10000u
#define MENU_SCAN_INTERVAL_MS 20000u
#define MENU_TX_QUIET_MS 2000u
#define MENU_TX_MAX_HOLD_MS 10000u
static u64 menu_tx_until, menu_hold_until;
static u64 menu_scan_after;
static bool scan_waiting;
#define SCAN_DEADLINE_MS ((u64)NW_SCAN_DEADLINE_MS)
#define CARRY_MAX_AGE_MS 120000u
static int narrow_enabled; /* kern.tb710fu_wifi_scan_narrow */
static int reuse_seconds; /* kern.tb710fu_wifi_scan_reuse */
static uint32_t reuse_count;
/* When the snapshot was taken, if a full scan made it and no join, link loss or
 * radio change came after it; else 0. */
static u64 full_snapshot_ms;
#define REUSE_MAX 2 /* answers per full scan: the repeats seen after a wake */
static unsigned reuse_run;
static bool reuse_open; /* from radio on to the first join: retries after a failed one want new results */
static struct nw_scan_narrow narrow;
static struct nw_bss_info *bss_spare; /* to merge an older snapshot; allocated on first use */
static bool spare_tried, sleep_tracked;
static struct { u8 length, ssid[32]; } scan_ssid; /* what a full follow-up asks for */
static unsigned long narrow_start;
/* Control sessions, 0 for none. A stopped supplicant starts no scan of its
 * own; any other may be about to reconnect with the scan it is asked for.
 * Radio-on leaves it stopped only if it holds a profile, else it selects a
 * network itself. An AUTHENTICATE since the last JOIN proves the profile. */
static struct { uint64_t stopped, profile; } supplicant;
/* jiffies stop during system sleep. slept_ms belongs to entries last heard
 * before slept_at; repeated short sleeps add up. */
static u64 clock_lead_ms, slept_ms;
static unsigned long slept_at;
static u64 join_deadline;
static bool join_waiting;
/* airportd retries as a new JOIN, so the supplicant's first-scan hint would
 * otherwise be installed again. Keep only the last pre-auth miss, never a key. */
static bool hint_awaiting_auth;
static struct { u64 until_ms; u8 length, ssid[32]; } missed_hint;
/* An association that misses its deadline is usually the firmware scan losing
 * arbitration, not a bad key. wpa_supplicant owns its own retry timer, so the
 * deadline may only re-arm a bounded number of times before we give up. */
#define JOIN_ATTEMPT_MAX 3
static unsigned join_attempts;
struct tx_packet { struct tx_packet *next; unsigned length, epoch; void *context; nw_packet_reader reader; void (*release)(void *); u8 bytes[]; };
static struct tx_packet *tx_head, *tx_tail;
static unsigned tx_count, tx_bytes, epoch;
static bool stopping;
static bool scan_ack_pending;
static struct work_struct transmit_work;
static void transmit(void);
static void transmit_run(struct work_struct *work) {
  (void)work; transmit(); nw_mainline_poll();
}

static int status_result(int result) {
  switch (result) {
  case NW_CONTROL_OK: return NW_RES_OK;
  case NW_CONTROL_AUTH_FAILED: return NW_RES_BAD_KEY;
  case NW_CONTROL_TIMED_OUT: return NW_RES_TIMEOUT;
  case NW_CONTROL_NOT_FOUND: return NW_RES_NOT_FOUND;
  case NW_CONTROL_UNSUPPORTED: return NW_RES_UNSUPPORTED;
  default: return NW_RES_FAILED;
  }
}
/* Read under boundary_lock. The UI may reuse a snapshot throughout an
 * association, including after sleep. Never make an old entry young again. */
static u32 bss_age_ms(const struct nw_bss_info *entry, u64 now) {
  if (now < bss_snapshot_ms || now - bss_snapshot_ms > 0xffffffffu - entry->age_ms)
    return 0xffffffffu;
  return entry->age_ms + (u32)(now - bss_snapshot_ms);
}
static bool hint_channel_valid(u32 frequency) {
  for (unsigned i = 0; i < status.channels; i++)
    if (status.channel_mhz[i] == frequency) return true;
  return false;
}
/* Worker only. Nothing to do while the switch is off. */
static void note_sleep(void) {
  if (!nw_wifi_scan_narrow_get()) { sleep_tracked = false; return; }
  if (!spare_tried) {
    struct nw_bss_info *spare = kcalloc(UI_BSS_MAX, sizeof(*spare), GFP_KERNEL);
    spare_tried = true; /* without it every scan stays full */
    lx_shared_spin_lock(&boundary_lock); bss_spare = spare; lx_shared_spin_unlock(&boundary_lock);
  }
  const u64 awake = lx_now_ns() / 1000000ULL, total = lx_boottime_ns() / 1000000ULL;
  const u64 lead = total > awake ? total - awake : 0;
  lx_shared_spin_lock(&boundary_lock);
  if (!sleep_tracked) { sleep_tracked = true; slept_ms = 0; slept_at = jiffies; }
  else if (lead > clock_lead_ms + 100) {
    if (time_after(jiffies, slept_at + 30 * HZ)) slept_ms = 0;
    slept_ms += lead - clock_lead_ms; slept_at = jiffies;
  }
  clock_lead_ms = lead;
  lx_shared_spin_unlock(&boundary_lock);
}
static bool supplicant_stopped(void) {
  return supplicant.stopped && supplicant.stopped == nw_cfg80211_owner();
}
/* Neither connected nor joining, and nobody about to change that. */
static bool narrow_idle(void) {
  return supplicant_stopped() && status.state < NW_STA_AUTH && status.state != NW_STA_OFF && !join_waiting && !radio.transition &&
    !radio.pending && (!ui.operation || ui.operation == NW_CONTROL_SCAN_REQUEST);
}
static u64 request_elapsed(void) {
  const u64 now = lx_now_ms(), left = scan_deadline > now ? scan_deadline - now : 0;
  return left < SCAN_DEADLINE_MS ? SCAN_DEADLINE_MS - left : 0;
}
/* A limited scan says nothing about the other channels. Append what the last
 * snapshot held for them, with its real age, behind the current entries.
 * The menu shows such a network for a bounded time only. */
static void carry_unvisited(const struct nw_bss_info *old, unsigned old_count, u64 now) {
  for (unsigned i = 0; i < old_count && bss_count < UI_BSS_MAX; i++) {
    unsigned j = 0;
    if (nw_scan_narrow_visited(&narrow, old[i].freq_mhz) || bss_age_ms(&old[i], now) > CARRY_MAX_AGE_MS) continue;
    while (j < bss_count && !(ether_addr_equal(bsses[j].bssid, old[i].bssid) && bsses[j].ssid_len == old[i].ssid_len &&
                              !memcmp(bsses[j].ssid, old[i].ssid, old[i].ssid_len))) j++;
    if (j < bss_count) continue;
    bsses[bss_count] = old[i];
    bsses[bss_count++].age_ms = bss_age_ms(&old[i], now);
  }
}
/* Returns whether a limited scan heard what was asked for. */
static bool scan_snapshot(struct net_device *dev) {
  struct cfg80211_registered_device *rdev = wiphy_to_rdev(dev->ieee80211_ptr->wiphy);
  struct cfg80211_internal_bss *entry;
  rcu_read_lock(); spin_lock_bh(&rdev->bss_lock); lx_shared_spin_lock(&boundary_lock);
  const u64 now = lx_boottime_ns() / 1000000ULL;
  const bool limited = narrow.running && bss_spare;
  const unsigned old_count = bss_count;
  struct nw_bss_info *old = bsses;
  bool found = false;
  if (limited) { bsses = bss_spare; bss_spare = old; }
  bss_count = 0;
  status.scan_seq++;
  status.listed5 = status.named5 = status.skipped5 = status.skip5 = 0;
  status.listed157 = status.named157 = 0;
  list_for_each_entry(entry, &rdev->bss_list, list) {
    if (bss_count == UI_BSS_MAX) break;
    const struct cfg80211_bss_ies *ies = rcu_dereference(entry->pub.ies);
    unsigned skip = nw_bss_skip_reasons(entry, jiffies);
    if (!ies || skip) {
      if (entry->pub.channel && entry->pub.channel->band == NL80211_BAND_5GHZ) {
        status.skipped5++;
        status.skip5 |= skip | (!ies ? 32u : 0u);
      }
      continue;
    }
    struct nw_bss_info *out = &bsses[bss_count++]; memset(out, 0, sizeof(*out));
    memcpy(out->bssid, entry->pub.bssid, ETH_ALEN);
    out->freq_mhz = entry->pub.channel->center_freq;
    out->signal_dbm = rdev->wiphy.signal_type == CFG80211_SIGNAL_TYPE_MBM ? entry->pub.signal / 100 : entry->pub.signal;
    out->caps = entry->pub.capability; out->beacon_int = entry->pub.beacon_interval;
    out->age_ms = jiffies_to_msecs(jiffies - entry->ts);
    out->ie_len = min_t(size_t, ies->len, sizeof(out->ie)); memcpy(out->ie, ies->data, out->ie_len);
    const struct element *ssid = cfg80211_find_elem(WLAN_EID_SSID, ies->data, ies->len);
    if (ssid && ssid->datalen <= 32) { out->ssid_len = ssid->datalen; memcpy(out->ssid, ssid->data, ssid->datalen); }
    if (limited) {
      if (time_before(entry->ts, slept_at)) out->age_ms = min_t(u64, out->age_ms + slept_ms, 0xffffffffu);
      if (!time_before(entry->ts, narrow_start) && nw_scan_narrow_visited(&narrow, out->freq_mhz) &&
          nw_scan_narrow_wanted(&narrow, out->ssid, out->ssid_len)) found = true;
    }
    if (entry->pub.channel->band == NL80211_BAND_5GHZ) {
      status.listed5++;
      if (out->ssid_len) status.named5++;
      if (out->freq_mhz == 5785) {
        status.listed157++;
        if (out->ssid_len) status.named157++;
      }
    }
  }
  if (limited) carry_unvisited(old, old_count, now);
  bss_snapshot_ms = now;
  nw_wifi_stats.bss_seen = bss_count;
  lx_shared_spin_unlock(&boundary_lock); spin_unlock_bh(&rdev->bss_lock); rcu_read_unlock();
  return found;
}
static int scan_plan(const u8 *marker, struct nw_scan_want *want) {
  lx_shared_spin_lock(&boundary_lock);
  narrow.enabled = nw_wifi_scan_narrow_get();
  int result = nw_scan_narrow_plan(&narrow, marker, scan_waiting && narrow_idle(), request_elapsed(), want);
  lx_shared_spin_unlock(&boundary_lock); return result;
}
static void scan_begin(const u16 *mhz, unsigned count, bool complete, unsigned long start) {
  lx_shared_spin_lock(&boundary_lock);
  nw_scan_narrow_begin(&narrow, mhz != NULL, complete, mhz, count); narrow_start = start;
  lx_shared_spin_unlock(&boundary_lock);
}
static int packet_read(void *context, size_t offset, void *destination, size_t length) {
  struct sk_buff *packet = context;
  if (offset > packet->len || length > packet->len - offset) return -EINVAL;
  return skb_copy_bits(packet, offset, destination, length);
}
static int input(struct net_device *dev, struct sk_buff *packet) {
  (void)dev;
  if (!skb_mac_header_was_set(packet) || skb_headroom(packet) < ETH_HLEN ||
      skb_mac_header(packet) != packet->data - ETH_HLEN) { rx_drops++; kfree_skb(packet); return -EINVAL; }
  skb_push(packet, ETH_HLEN);
  if (nw_events.rx_packet) {
    nw_wifi_stats.frames++; nw_events.rx_packet(packet, packet->len, packet_read);
    kfree_skb(packet); return 0;
  }
  if (skb_linearize(packet)) { rx_drops++; kfree_skb(packet); return -ENOMEM; }
  nw_wifi_stats.frames++;
  if (nw_events.rx) nw_events.rx(packet->data, packet->len); else rx_drops++;
  kfree_skb(packet); return 0;
}
static void input_flush(struct net_device *dev) { (void)dev; if (nw_events.rx_flush) nw_events.rx_flush(); }
/* Called from the worker under the wiphy lock. Publish only the bands this
 * station scans and the kernel's applied domain, never a nearby AP's hint. */
static void update_channels(struct wiphy *wiphy) {
  uint16_t mhz[NW_WIFI_MAX_CHANNELS];
  unsigned count = 0;
  char country[2] = {'X', 'X'};
  rcu_read_lock();
  const struct ieee80211_regdomain *regd = rcu_dereference(wiphy->regd);
  if (regd && regd->alpha2[0] >= 'A' && regd->alpha2[0] <= 'Z' &&
      regd->alpha2[1] >= 'A' && regd->alpha2[1] <= 'Z')
    memcpy(country, regd->alpha2, sizeof(country));
  rcu_read_unlock();
  for (unsigned band = 0; band < NUM_NL80211_BANDS; band++) {
    const struct ieee80211_supported_band *sb = wiphy->bands[band];
    if (!sb) continue;
    for (int i = 0; i < sb->n_channels && count < NW_WIFI_MAX_CHANNELS; i++)
      if (nw_scan_channel_usable(&sb->channels[i])) mhz[count++] = sb->channels[i].center_freq;
  }
  lx_shared_spin_lock(&boundary_lock);
  memcpy(status.alpha2, country, sizeof(country));
  memcpy(status.channel_mhz, mhz, count * sizeof(mhz[0]));
  status.channels = count;
  lx_shared_spin_unlock(&boundary_lock);
}
static void ready(struct net_device *dev) {
  dev->input = input; dev->input_flush = input_flush;
  lx_shared_spin_lock(&boundary_lock);
  memcpy(status.mac, dev->dev_addr, ETH_ALEN); status.state = NW_STA_IDLE;
  lx_shared_spin_unlock(&boundary_lock);
  nw_wifi_hw_ready(wiphy_to_ieee80211_hw(dev->ieee80211_ptr->wiphy));
  nw_wifi_stats.stage = 4;
}
static void note_attempt(unsigned gen, unsigned mhz, unsigned stage, int result, unsigned match, unsigned skip) {
  if (mhz < 5000 || mhz >= 5925) return;
  lx_shared_spin_lock(&boundary_lock);
  status.last5_gen = gen; status.last5_mhz = mhz; status.last5_stage = stage;
  status.last5_rc = result; status.last5_match = match; status.last5_skip = skip;
  lx_shared_spin_unlock(&boundary_lock);
}
static void clear_connection(unsigned state) {
  full_snapshot_ms = 0;
  menu_tx_until = menu_hold_until = 0;
  hint_awaiting_auth = false;
  status.tx_rate_100kbps = 0;
  status.state = state; memset(status.bssid, 0, sizeof(status.bssid));
  status.ssid_len = 0; memset(status.ssid, 0, sizeof(status.ssid)); status.freq_mhz = 0; status.signal_dbm = 0;
}
static void event(unsigned operation, int result, const struct nw_control_view *view) {
  if (stopping) return;
  struct net_device *dev = nw_cfg80211_primary();
  uint32_t value; size_t length;
  if (operation == NW_CONTROL_SCAN_DONE) {
    /* Wake the UI even on abort, without publishing partial results as new. */
    bool found = false;
    const bool renewed = !result && dev;
    if (renewed) { found = scan_snapshot(dev); nw_wifi_stats.scans++; }
    lx_log(6, "wifi: scan done gen=%llu status=%d", (unsigned long long)view->header.generation, result);
    lx_shared_spin_lock(&boundary_lock);
    if (renewed) { full_snapshot_ms = !narrow.running && narrow.complete && !radio.transition ? bss_snapshot_ms : 0; reuse_run = 0; }
    const u32 took = status.state < NW_STA_AUTH ? jiffies_to_msecs(jiffies - narrow_start) : 0;
    if (nw_scan_narrow_finish(&narrow, !result, found, scan_waiting && !ui.operation && narrow_idle(),
                              request_elapsed(), took) == NW_SCAN_FOLLOW_UP) {
      /* Same request, same deadline: the caller hears only the full scan. */
      memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_SCAN_REQUEST;
      ui.ssid_length = scan_ssid.length; memcpy(ui.ssid, scan_ssid.ssid, scan_ssid.length);
      lx_shared_spin_unlock(&boundary_lock);
      lx_log(6, "wifi: limited scan missed, full scan follows"); return;
    }
    scan_waiting = false; if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE; lx_shared_spin_unlock(&boundary_lock);
    if (nw_events.scan_done) nw_events.scan_done(); return;
  }
  if (operation == NW_CONTROL_SCAN) {
    /* Refused, so no SCAN_DONE follows. A request still queued here is not the refused one. */
    lx_shared_spin_lock(&boundary_lock);
    bool answer = scan_waiting && ui.operation != NW_CONTROL_SCAN_REQUEST;
    if (answer) {
      const u64 now = lx_now_ms(); nw_scan_narrow_refused(&narrow);
      /* airportd repeats a failed scan at once: let repeats wait for a short deadline. */
      if (refused_once && now - refused_ms < REFUSED_INTERVAL_MS) { scan_deadline = min_t(u64, scan_deadline, now + REFUSED_INTERVAL_MS); answer = false; }
      else scan_waiting = false;
      refused_once = true; refused_ms = now;
      if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;
    }
    lx_shared_spin_unlock(&boundary_lock);
    if (answer && nw_events.scan_done) nw_events.scan_done();
    return;
  }
  lx_shared_spin_lock(&boundary_lock);
  if (radio.transition || ui.operation == NW_CONTROL_JOIN_REQUEST || ui.operation == NW_CONTROL_DISCONNECT_REQUEST) {
    lx_shared_spin_unlock(&boundary_lock); return;
  }
  switch (operation) {
  case NW_CONTROL_AUTHENTICATE: {
    hint_awaiting_auth = false;
    supplicant.stopped = 0; supplicant.profile = view->header.session;
    status.state = NW_STA_AUTH;
    const void *ssid = nw_control_get(view, NW_CONTROL_ATTR_SSID, &length);
    if (ssid && length <= 32) { status.ssid_len = length; memcpy(status.ssid, ssid, length); }
    break;
  }
  case NW_CONTROL_ASSOC_RESULT: {
    hint_awaiting_auth = false;
    if (nw_control_get_u32(view, NW_CONTROL_ATTR_STATUS_CODE, &value) || value) {
      join_waiting = false; join_attempts = 0;
      clear_connection(NW_STA_IDLE); status.result = NW_RES_REJECTED;
      lx_shared_spin_unlock(&boundary_lock); if (nw_events.connect_done) nw_events.connect_done(NW_RES_REJECTED); return;
    }
    status.state = NW_STA_KEYS;
    const void *address = nw_control_get(view, NW_CONTROL_ATTR_BSSID, &length);
    if (address && length == ETH_ALEN) memcpy(status.bssid, address, ETH_ALEN);
    if (!nw_control_get_u32(view, NW_CONTROL_ATTR_FREQUENCY, &value)) status.freq_mhz = value;
    for (unsigned i = 0; i < bss_count; i++) if (ether_addr_equal(bsses[i].bssid, status.bssid)) { status.signal_dbm = bsses[i].signal_dbm; break; }
    if (!nw_control_get_u32(view, NW_CONTROL_ATTR_SIGNAL, &value) && (s32)value >= -127 && (s32)value < 0)
      status.signal_dbm = (s32)value;
    break;
  }
  case NW_CONTROL_SET_PORT:
    if (result && status.state != NW_STA_UP) {
      join_waiting = false; join_attempts = 0;
      status.state = NW_STA_UP; status.result = NW_RES_OK;
      menu_scan_after = lx_boottime_ns() / 1000000ULL + MENU_SCAN_SETTLE_MS;
      lx_shared_spin_unlock(&boundary_lock); if (nw_events.connect_done) nw_events.connect_done(NW_RES_OK); return;
    }
    if (!result && status.state == NW_STA_UP) {
      clear_connection(NW_STA_IDLE); epoch++;
      lx_shared_spin_unlock(&boundary_lock);
      if (nw_events.link_lost) nw_events.link_lost(WLAN_REASON_UNSPECIFIED);
      return;
    }
    break;
  case NW_CONTROL_SET_OPERSTATE:
    if (!result && status.state == NW_STA_UP) {
      clear_connection(NW_STA_IDLE); epoch++;
      lx_shared_spin_unlock(&boundary_lock);
      if (nw_events.link_lost) nw_events.link_lost(WLAN_REASON_UNSPECIFIED);
      return;
    }
    break;
  case NW_CONTROL_DISCONNECTED: {
    bool notify = status.state == NW_STA_UP;
    bool failed_join = join_waiting; join_waiting = false; join_attempts = 0;
    clear_connection(status.state == NW_STA_OFF ? NW_STA_OFF : NW_STA_IDLE); epoch++;
    lx_shared_spin_unlock(&boundary_lock);
    if (notify && nw_events.link_lost) {
      value = 0; nw_control_get_u32(view, NW_CONTROL_ATTR_REASON, &value); nw_events.link_lost(value);
    }
    if (failed_join && nw_events.connect_done) nw_events.connect_done(NW_RES_REJECTED);
    return;
  }
  case NW_CONTROL_REPORT_RESULT:
    if (!nw_control_get_u32(view, NW_CONTROL_ATTR_REASON, &value) && value == NW_CONTROL_SCAN_REQUEST) {
      scan_waiting = false; if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;
      lx_shared_spin_unlock(&boundary_lock); if (nw_events.scan_done) nw_events.scan_done(); return;
    }
    if (result) {
      join_waiting = false; join_attempts = 0;
      clear_connection(NW_STA_IDLE); status.result = status_result(result);
      int completion = status.result; lx_shared_spin_unlock(&boundary_lock);
      if (nw_events.connect_done) nw_events.connect_done(completion); return;
    }
    break;
  }
  lx_shared_spin_unlock(&boundary_lock);
}
int nw_mainline_init(void) {
  bss_snapshot_ms = full_snapshot_ms = menu_scan_after = menu_tx_until = menu_hold_until = 0;
  hint_awaiting_auth = false; memset(&missed_hint, 0, sizeof(missed_hint));
  spin_lock_init(&boundary_lock); memset(&status, 0, sizeof(status)); stopping = false;
  memzero_explicit(&ui, sizeof(ui)); bss_count = rx_drops = 0; scan_ack_pending = false;
  memset(&radio, 0, sizeof(radio)); radio.enabled = true; scan_waiting = false; scan_deadline = 0;
  /* The radio is powered as soon as the module starts, so the station is idle and
   * not off. Leaving the zeroed NW_STA_OFF here makes every caller that asks for
   * the radio power read "off" until a join happens, and macOS then writes power
   * zero back and never associates. */
  status.state = NW_STA_IDLE;
  join_waiting = false; join_deadline = 0; join_attempts = 0;
  INIT_WORK(&transmit_work, transmit_run);
  /* Keep the UI snapshot outside the kernel collection's fixed data gap. */
  bsses = kcalloc(UI_BSS_MAX, sizeof(*bsses), GFP_KERNEL);
  if (!bsses) return -ENOMEM;
  memset(&supplicant, 0, sizeof(supplicant)); memset(&narrow, 0, sizeof(narrow)); memset(&scan_ssid, 0, sizeof(scan_ssid));
  slept_ms = clock_lead_ms = 0; spare_tried = sleep_tracked = refused_once = false; reuse_open = true;
  const struct nw_cfg80211_observer callbacks = { .ready = ready, .event = event, .channels = update_channels, .attempt = note_attempt,
    .scan_plan = scan_plan, .scan_begin = scan_begin };
  nw_cfg80211_observe(&callbacks);
  return 0;
}
static bool in_snapshot(const u8 *ssid, size_t length) {
  for (unsigned i = 0; i < bss_count; i++)
    if (length && bsses[i].ssid_len == length && !memcmp(bsses[i].ssid, ssid, length)) return true;
  return false;
}
/* Under boundary_lock. A request that was not fully understood gets a real
 * scan, and so does one whose names are all missing from the snapshot. */
static bool reusable(const u8 *ssid, size_t length, const struct nw_scan_want *want) {
  const u64 now = lx_boottime_ns() / 1000000ULL;
  if (!reuse_open || !full_snapshot_ms || !bss_count || reuse_run >= REUSE_MAX || !want || !want->channels || now < full_snapshot_ms ||
      now - full_snapshot_ms >= 1000ULL * (unsigned)nw_wifi_scan_reuse_get()) return false;
  if (length && !in_snapshot(ssid, length)) return false;
  for (unsigned i = 0; i < want->names; i++)
    if (in_snapshot(want->name[i].bytes, want->name[i].length)) return true;
  return !want->names;
}
static int request_scan(const u8 *ssid, size_t length, bool menu, const struct nw_scan_want *want) {
  if (length > 32 || (length && !ssid)) return -EINVAL;
  lx_shared_spin_lock(&boundary_lock);
  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }
  if (scan_waiting) { nw_scan_narrow_share(&narrow, want); lx_shared_spin_unlock(&boundary_lock); return 0; } /* Coalesce duplicate UI scan requests. */
  if (menu && (status.state >= NW_STA_AUTH || join_waiting || ui.operation || radio.transition)) {
    const u64 now = lx_boottime_ns() / 1000000ULL;
    if (status.state != NW_STA_UP || join_waiting || ui.operation || radio.transition ||
        now < menu_scan_after || (bss_count && now >= bss_snapshot_ms &&
        now - bss_snapshot_ms < MENU_SCAN_INTERVAL_MS)) {
      lx_shared_spin_unlock(&boundary_lock);
      return NW_MENU_CACHED;
    }
    /* A wildcard scan under load on 5 GHz can leave TX completions ageing
     * out after returning to the home channel. Prefer the last snapshot
     * during a burst. Never renew its timestamp or extend the hold on TX.
     * A quiet retry can scan immediately, even before the hard deadline. */
    if (!length && bss_count && status.freq_mhz >= 5000 && status.freq_mhz < 5925 &&
        (tx_count || now < menu_tx_until)) {
      if (!menu_hold_until) menu_hold_until = now + MENU_TX_MAX_HOLD_MS;
      if (now < menu_hold_until) {
        lx_shared_spin_unlock(&boundary_lock);
        return NW_MENU_CACHED;
      }
    }
    menu_hold_until = 0;
    menu_scan_after = now + MENU_SCAN_INTERVAL_MS;
  }
  /* After a wake macOS asks for the same full scan up to three times in a row.
   * An answer from here never renews the snapshot. */
  if (menu && status.state < NW_STA_AUTH && !join_waiting && !ui.operation && !radio.transition &&
      reusable(ssid, length, want)) {
    reuse_run++; __atomic_add_fetch(&reuse_count, 1u, __ATOMIC_RELAXED);
    lx_shared_spin_unlock(&boundary_lock); return NW_MENU_REUSED;
  }
  if (!ui.operation || ui.operation == NW_CONTROL_SCAN_REQUEST) {
    memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_SCAN_REQUEST;
    ui.ssid_length = length; if (length) memcpy(ui.ssid, ssid, length);
    scan_ssid.length = length; if (length) memcpy(scan_ssid.ssid, ssid, length);
    narrow.enabled = nw_wifi_scan_narrow_get();
    if (nw_scan_narrow_arm(&narrow, want, menu && bss_spare && narrow_idle(), ui.ssid)) ui.ssid_length = NW_SCAN_MARKER_BYTES;
    scan_waiting = true; scan_deadline = lx_now_ms() + SCAN_DEADLINE_MS;
  } else scan_ack_pending = true;
  lx_shared_spin_unlock(&boundary_lock); return 0;
}
int nw_wifi_scan(const u8 *ssid, size_t length) { return request_scan(ssid, length, false, NULL); }
int nw_wifi_menu_scan(const u8 *ssid, size_t length) { return request_scan(ssid, length, true, NULL); }
int nw_wifi_menu_scan_channels(const u8 *ssid, size_t length, const struct nw_scan_want *want) { return request_scan(ssid, length, true, want); }
void nw_wifi_menu_scan_share(const struct nw_scan_want *want) {
  lx_shared_spin_lock(&boundary_lock); if (scan_waiting) nw_scan_narrow_share(&narrow, want); lx_shared_spin_unlock(&boundary_lock);
}
void nw_wifi_scan_reuse_set(int seconds) { __atomic_store_n(&reuse_seconds, seconds, __ATOMIC_RELEASE); }
int nw_wifi_scan_reuse_get(void) { return __atomic_load_n(&reuse_seconds, __ATOMIC_ACQUIRE); }
uint32_t nw_wifi_scan_reuse_count(void) { return __atomic_load_n(&reuse_count, __ATOMIC_RELAXED); }
void nw_wifi_scan_narrow_set(int enabled) { __atomic_store_n(&narrow_enabled, enabled != 0, __ATOMIC_RELEASE); }
int nw_wifi_scan_narrow_get(void) { return __atomic_load_n(&narrow_enabled, __ATOMIC_ACQUIRE); }
void nw_wifi_scan_narrow_stats_get(struct nw_scan_narrow_stats *out) {
  *out = (struct nw_scan_narrow_stats){ narrow.requested, narrow.scanned, narrow.narrow, narrow.full, narrow.missed, narrow.full_owed || narrow.missed_wake };
}
int nw_wifi_connect(const u8 *ssid, size_t length, const u8 *address, const char *password, size_t password_length) {
  if (!ssid || !length || length > 32 || password_length > 64 ||
      (password && password_length < 8) || (!password && password_length)) return -EINVAL;
  lx_shared_spin_lock(&boundary_lock);
  if (stopping || !radio.enabled) { lx_shared_spin_unlock(&boundary_lock); return -ENETDOWN; }
  if (ui.operation == NW_CONTROL_DISCONNECT_REQUEST) { lx_shared_spin_unlock(&boundary_lock); return -EBUSY; }
  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }
  supplicant.stopped = supplicant.profile = 0;
  memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_JOIN_REQUEST;
  memcpy(ui.ssid, ssid, length); ui.ssid_length = length;
  if (address) { ui.has_bssid = 1; memcpy(ui.bssid, address, ETH_ALEN); }
  /* The Settings list already identifies candidate channels. Limit only the
   * first scan, leaving upstream free to expand its search on a later retry. */
  int best_signal = -200;
  const u64 now = lx_boottime_ns() / 1000000ULL;
  for (unsigned i = 0; i < bss_count; i++) {
    const struct nw_bss_info *bss = &bsses[i];
    if (bss->ssid_len != length || memcmp(bss->ssid, ssid, length) ||
        bss_age_ms(bss, now) >= JOIN_HINT_MAX_AGE_MS || !hint_channel_valid(bss->freq_mhz) ||
        (address && !ether_addr_equal(address, bss->bssid)) || bss->signal_dbm <= best_signal) continue;
    best_signal = bss->signal_dbm; ui.frequency = bss->freq_mhz;
    ui.hint_until = now + (JOIN_HINT_MAX_AGE_MS - bss_age_ms(bss, now));
  }
  /* Drop only the optional speed-up. Explicit peer constraints, the SSID,
   * security profile and the kernel's channel policy remain authoritative. */
  if (missed_hint.length == length && now < missed_hint.until_ms &&
      !memcmp(missed_hint.ssid, ssid, length))
    ui.frequency = 0;
  memset(&missed_hint, 0, sizeof(missed_hint));
  if (password) { ui.password_length = password_length; memcpy(ui.password, password, password_length); }
  reuse_open = false;
  clear_connection(NW_STA_AUTH); status.ssid_len = length; memcpy(status.ssid, ssid, length); epoch++;
  join_waiting = true; join_deadline = lx_now_ms() + 30000; join_attempts = 0;
  lx_shared_spin_unlock(&boundary_lock); return 0;
}
void nw_wifi_disconnect(void) {
  lx_shared_spin_lock(&boundary_lock); memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_DISCONNECT_REQUEST;
  if (join_waiting && hint_awaiting_auth && status.state == NW_STA_AUTH && status.ssid_len) {
    missed_hint.length = status.ssid_len;
    memcpy(missed_hint.ssid, status.ssid, status.ssid_len);
    missed_hint.until_ms = lx_boottime_ns() / 1000000ULL + JOIN_HINT_MAX_AGE_MS;
  }
  join_waiting = false; join_attempts = 0;
  if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }
  clear_connection(radio.enabled ? NW_STA_IDLE : NW_STA_OFF); epoch++; lx_shared_spin_unlock(&boundary_lock);
}
int nw_wifi_disconnect_pending(void) {
  lx_shared_spin_lock(&boundary_lock);
  int pending = ui.operation == NW_CONTROL_DISCONNECT_REQUEST;
  lx_shared_spin_unlock(&boundary_lock);
  return pending;
}
void nw_wifi_power(int enabled) {
  lx_shared_spin_lock(&boundary_lock);
  /* macOS rewrites the power state on every settings change and after every
   * link event, so the same value arrives repeatedly. Only a real transition
   * may drop the pending request, the join deadline and the live connection;
   * otherwise a repeated "on" aborts an association that is already running. */
  const bool changed = radio.enabled != !!enabled;
  /* Repeated writes are common at link-up. Preserve the first vote and
   * retries after a failed enable, but never mask SET_PORT for a no-op. */
  if (!changed && (radio.pending || radio.applied)) {
    lx_shared_spin_unlock(&boundary_lock);
    return;
  }
  if (changed) {
    radio.transition = true; reuse_open = !!enabled;
    memset(&missed_hint, 0, sizeof(missed_hint));
    memzero_explicit(&ui, sizeof(ui));
    join_waiting = false; join_attempts = 0;
    if (scan_waiting) { scan_waiting = false; scan_ack_pending = true; }
    clear_connection(enabled ? NW_STA_IDLE : NW_STA_OFF);
    epoch++;
  }
  radio.pending = true; radio.enabled = !!enabled; radio.revision++;
  lx_shared_spin_unlock(&boundary_lock);
}
int nw_wifi_bss_count(void) { lx_shared_spin_lock(&boundary_lock); unsigned count = bss_count; lx_shared_spin_unlock(&boundary_lock); return count; }
int nw_wifi_bss_get(int index, struct nw_bss_info *out) {
  if (!out) return -EINVAL; lx_shared_spin_lock(&boundary_lock);
  int result = index < 0 || (unsigned)index >= bss_count ? -ENOENT : 0;
  if (!result) {
    *out = bsses[index];
    out->age_ms = bss_age_ms(out, lx_boottime_ns() / 1000000ULL);
  }
  lx_shared_spin_unlock(&boundary_lock); return result;
}
void nw_wifi_status_get(struct nw_wifi_status *out) { lx_shared_spin_lock(&boundary_lock); *out = status; lx_shared_spin_unlock(&boundary_lock); }
/* mac80211 sends a null frame and disconnects if it is never acknowledged. */
void nw_wifi_link_probe(void) {
  struct net_device *dev = nw_cfg80211_primary(); struct nw_wifi_status now; nw_wifi_status_get(&now);
  if (now.state != NW_STA_UP || !dev || !netif_running(dev)) return;
  struct ieee80211_vif *vif = wdev_to_ieee80211_vif(dev->ieee80211_ptr);
  if (vif) ieee80211_beacon_loss(vif);
}
void nw_mainline_rate_update(const u8 *bssid, unsigned rate) {
  lx_shared_spin_lock(&boundary_lock);
  if (status.state == NW_STA_UP && ether_addr_equal(status.bssid, bssid)) status.tx_rate_100kbps = rate;
  lx_shared_spin_unlock(&boundary_lock);
}
void nw_mainline_signal_update(const u8 *bssid, int signal) {
  if (signal < -127 || signal >= 0) return;
  struct nw_wifi_status snapshot; bool changed = false;
  lx_shared_spin_lock(&boundary_lock);
  if (status.state == NW_STA_UP && ether_addr_equal(status.bssid, bssid) &&
      (!status.signal_dbm || signal - status.signal_dbm >= 3 || status.signal_dbm - signal >= 3)) {
    status.signal_dbm = signal; snapshot = status; changed = true;
  }
  lx_shared_spin_unlock(&boundary_lock);
  if (changed && nw_events.link_update) nw_events.link_update(&snapshot);
}
static int queue_packet(struct tx_packet *packet) {
  unsigned length = packet->length; packet->next = NULL;
  lx_shared_spin_lock(&boundary_lock);
  if (stopping || status.state != NW_STA_UP || tx_count >= 256 || tx_bytes + length > 512 * 1024) {
    lx_shared_spin_unlock(&boundary_lock); lx_free(packet); return -ENOBUFS;
  }
  packet->epoch = epoch;
  if (!tx_count && status.freq_mhz >= 5000 && status.freq_mhz < 5925)
    menu_tx_until = lx_boottime_ns() / 1000000ULL + MENU_TX_QUIET_MS;
  if (tx_tail) tx_tail->next = packet; else tx_head = packet;
  tx_tail = packet; tx_count++; tx_bytes += length; lx_shared_spin_unlock(&boundary_lock); return 0;
}
int nw_wifi_tx(const u8 *bytes, size_t length) {
  if (!bytes || length < ETH_HLEN || length > 2000) return -EINVAL;
  struct tx_packet *packet = lx_alloc(sizeof(*packet) + length, 1);
  if (!packet) return -ENOMEM;
  packet->length = length; memcpy(packet->bytes, bytes, length); return queue_packet(packet);
}
int nw_wifi_tx_packet(void *context, size_t length, nw_packet_reader reader, void (*release)(void *)) {
  if (!context || !reader || !release || length < ETH_HLEN || length > 2000) return -EINVAL;
  struct tx_packet *packet = lx_alloc(sizeof(*packet), 1);
  if (!packet) return -ENOMEM;
  packet->length = length; packet->context = context; packet->reader = reader; packet->release = release;
  return queue_packet(packet);
}
static void transmit(void) {
  u64 started = lx_now_ns();
  for (unsigned budget = 0; budget < 64; budget++) {
    lx_shared_spin_lock(&boundary_lock); struct tx_packet *item = tx_head;
    bool allowed = !stopping && status.state == NW_STA_UP && item && item->epoch == epoch;
    if (item) { tx_head = item->next; if (!tx_head) tx_tail = NULL; tx_count--; tx_bytes -= item->length; }
    lx_shared_spin_unlock(&boundary_lock); if (!item) return;
    struct net_device *dev = nw_cfg80211_primary();
    if (allowed && dev && netif_running(dev)) {
      unsigned reserve = dev->needed_headroom + 64;
      struct sk_buff *packet = alloc_skb(reserve + item->length + dev->needed_tailroom, GFP_KERNEL);
      if (packet) {
        skb_reserve(packet, reserve); void *destination = skb_put(packet, item->length);
        int error = item->reader ? item->reader(item->context, 0, destination, item->length) : 0;
        if (!item->reader) memcpy(destination, item->bytes, item->length);
        if (error) { kfree_skb(packet); packet = NULL; }
      }
      if (packet) {
        packet->dev = dev; packet->protocol = get_unaligned((__be16 *)(packet->data + 12));
        skb_reset_mac_header(packet); skb_set_network_header(packet, ETH_HLEN); packet->ip_summed = CHECKSUM_NONE;
        dev_queue_xmit(packet);
      }
    }
    if (item->release) item->release(item->context);
    lx_free(item);
    if (lx_now_ns() - started >= 2000000ULL) return;
  }
}
void nw_mainline_run(void) {
  note_sleep();
  bool timed_out = false, rearmed = false; unsigned attempt = 0;
  lx_shared_spin_lock(&boundary_lock);
  if (join_waiting && lx_now_ms() >= join_deadline) {
    if (status.state == NW_STA_UP) {
      /* The link came up before the deadline was noticed; stop waiting. */
      join_waiting = false; join_attempts = 0;
    } else if (++join_attempts < JOIN_ATTEMPT_MAX) {
      /* A deadline that expires while the SME is still trying is recoverable:
       * re-arm it a bounded number of times instead of tearing the association
       * down and leaving the interface idle until the user selects a network.
       * wpa_supplicant keeps its own retry timer running across these. */
      join_deadline = lx_now_ms() + 30000;
      rearmed = true; attempt = join_attempts;
    } else {
      join_waiting = false; timed_out = true;
      memzero_explicit(&ui, sizeof(ui)); ui.operation = NW_CONTROL_DISCONNECT_REQUEST;
      clear_connection(NW_STA_IDLE); status.result = NW_RES_TIMEOUT; epoch++;
    }
  }
  lx_shared_spin_unlock(&boundary_lock);
  /* Logging is kept outside the lock: lx_log may sleep. */
  if (rearmed) lx_log(6, "wifi: join still pending, attempt %u", attempt);
  if (timed_out && nw_events.connect_done) nw_events.connect_done(NW_RES_TIMEOUT);
  bool power_pending, power_enabled; unsigned power_revision;
  lx_shared_spin_lock(&boundary_lock); power_pending = radio.pending; power_enabled = radio.enabled; power_revision = radio.revision; lx_shared_spin_unlock(&boundary_lock);
  if (power_pending) {
    int result = nw_cfg80211_set_power(power_enabled);
    if (!result) {
      lx_shared_spin_lock(&boundary_lock);
      bool same_vote = radio.revision == power_revision;
      if (same_vote) { radio.pending = radio.transition = false; radio.applied = true; }
      lx_shared_spin_unlock(&boundary_lock);
      if (same_vote) {
        u8 bytes[64]; struct nw_control_builder b;
        const bool sent = !nw_cfg80211_event_begin(&b, bytes, sizeof(bytes), NW_CONTROL_POWER_REQUEST, 0) &&
            !nw_control_put_u32(&b, NW_CONTROL_ATTR_OPERSTATE, power_enabled) && !nw_cfg80211_event_send(&b);
        lx_shared_spin_lock(&boundary_lock);
        if (radio.revision == power_revision) {
          if (!power_enabled) { supplicant.stopped = sent ? nw_cfg80211_owner() : 0; nw_scan_narrow_radio_off(&narrow); }
          else if (supplicant.profile != nw_cfg80211_owner()) supplicant.stopped = 0;
        }
        lx_shared_spin_unlock(&boundary_lock);
        lx_log(6, "wifi: radio %s applied", power_enabled ? "on" : "off");
      }
    } else {
      nw_wifi_stats.last_err = result;
      /* An unsuccessful enable remains off; a new UI request can retry it. */
      lx_shared_spin_lock(&boundary_lock); if (radio.revision == power_revision) { radio.pending = radio.transition = radio.applied = false; radio.enabled = false; clear_connection(NW_STA_OFF); }
      lx_shared_spin_unlock(&boundary_lock); lx_log(4, "wifi: radio request failed: %d", result);
    }
  }
  struct ui_request pending;
  lx_shared_spin_lock(&boundary_lock);
  if (scan_waiting && lx_now_ms() >= scan_deadline) {
    scan_waiting = false; scan_ack_pending = true; nw_scan_narrow_disarm(&narrow);
    if (ui.operation == NW_CONTROL_SCAN_REQUEST) memzero_explicit(&ui, sizeof(ui));
    if (status.state == NW_STA_SCANNING) status.state = NW_STA_IDLE;
  }
  bool scan_ack = scan_ack_pending; scan_ack_pending = false;
  /* A delayed handoff must not turn a stale optional hint into a pinned
   * scan. Preserve the explicit BSSID and the original JOIN deadline. */
  if (ui.operation == NW_CONTROL_JOIN_REQUEST && ui.frequency &&
      (lx_boottime_ns() / 1000000ULL >= ui.hint_until || !hint_channel_valid(ui.frequency)))
    ui.frequency = 0;
  /* The supplicant may have changed since the request was queued. */
  if (ui.operation == NW_CONTROL_SCAN_REQUEST && !supplicant_stopped() && nw_scan_narrow_marker(ui.ssid, ui.ssid_length)) {
    nw_scan_narrow_disarm(&narrow); memset(ui.ssid, 0, sizeof(ui.ssid));
    ui.ssid_length = scan_ssid.length; memcpy(ui.ssid, scan_ssid.ssid, scan_ssid.length);
  }
  pending = ui; bool power_changing = radio.pending; lx_shared_spin_unlock(&boundary_lock);
  if (scan_ack && nw_events.scan_done) nw_events.scan_done();
  if (power_changing) { memzero_explicit(&pending, sizeof(pending)); nw_mainline_poll(); return; }
  if (pending.operation) {
    u8 bytes[256]; struct nw_control_builder b;
    int result = nw_cfg80211_event_begin(&b, bytes, sizeof(bytes), pending.operation, 0);
    if (!result && pending.operation == NW_CONTROL_JOIN_REQUEST) {
      result = nw_cfg80211_begin_attempt();
      if (!result) {
        result = nw_cfg80211_event_begin(&b, bytes, sizeof(bytes), pending.operation, 0) ||
          nw_control_put(&b, NW_CONTROL_ATTR_SSID, pending.ssid, pending.ssid_length) ||
          nw_control_put(&b, NW_CONTROL_ATTR_PASSWORD, pending.password, pending.password_length) ||
          (pending.frequency && nw_control_put_u32(&b, NW_CONTROL_ATTR_FREQUENCY, pending.frequency)) ||
          (pending.has_bssid && nw_control_put(&b, NW_CONTROL_ATTR_BSSID, pending.bssid, ETH_ALEN));
      }
    } else if (!result && pending.operation == NW_CONTROL_DISCONNECT_REQUEST) {
      result = nw_cfg80211_begin_attempt();
      if (!result) nw_cfg80211_event_begin(&b, bytes, sizeof(bytes), pending.operation, 0);
    } else if (!result && pending.operation == NW_CONTROL_SCAN_REQUEST && pending.ssid_length) {
      result = nw_control_put(&b, NW_CONTROL_ATTR_SSID, pending.ssid, pending.ssid_length);
    }
    if (!result) result = nw_cfg80211_event_send(&b);
    if (!result && pending.operation == NW_CONTROL_JOIN_REQUEST)
      lx_log(6, "wifi: join queued hint_mhz=%u pinned=%u", pending.frequency, pending.has_bssid);
    if (!result) {
      lx_shared_spin_lock(&boundary_lock);
      if (!memcmp(&ui, &pending, sizeof(ui))) {
        memzero_explicit(&ui, sizeof(ui));
        if (pending.operation == NW_CONTROL_SCAN_REQUEST && status.state == NW_STA_IDLE) status.state = NW_STA_SCANNING;
        if (pending.operation == NW_CONTROL_DISCONNECT_REQUEST) supplicant.stopped = nw_cfg80211_owner();
        if (pending.operation == NW_CONTROL_JOIN_REQUEST) {
          hint_awaiting_auth = pending.frequency != 0;
          status.state = NW_STA_AUTH; status.result = NW_RES_OK; epoch++;
        }
      }
      lx_shared_spin_unlock(&boundary_lock);
    }
    memzero_explicit(bytes, sizeof(bytes));
  }
  memzero_explicit(&pending, sizeof(pending)); nw_mainline_poll();
}
void nw_mainline_poll(void) {
  /* ndo_start_xmit is a nonblocking softirq entry in Linux. Let data move
   * through firmware/control waits; it never acquires the wiphy mutex. */
  if (nw_mainline_pending() && !stopping) queue_work(system_bh_wq, &transmit_work);
}
void nw_mainline_shutdown(void) {
  lx_shared_spin_lock(&boundary_lock); stopping = true; join_waiting = false; join_attempts = 0; memzero_explicit(&ui, sizeof(ui)); clear_connection(NW_STA_OFF); epoch++;
  memset(&missed_hint, 0, sizeof(missed_hint));
  lx_shared_spin_unlock(&boundary_lock);
  cancel_work_sync(&transmit_work);
  while (nw_mainline_pending()) transmit();
  lx_shared_spin_lock(&boundary_lock); struct nw_bss_info *snapshot = bsses, *spare = bss_spare; bsses = bss_spare = NULL; bss_count = 0; lx_shared_spin_unlock(&boundary_lock);
  kfree(snapshot); kfree(spare);
}
int nw_mainline_pending(void) { lx_shared_spin_lock(&boundary_lock); bool pending = tx_count != 0; lx_shared_spin_unlock(&boundary_lock); return pending; }
unsigned nw_rx_backlog(void) { return 0; } /* Input is delivered at the NAPI boundary, without another RX queue. */
unsigned nw_rx_dropped(void) { return rx_drops; }
