#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../src/nw_country_policy.h"
static struct nw_country_policy p; static uint64_t now = 20000, slept;
static int due(int enabled) { return nw_country_due(&p, enabled, now, now + slept); }
static void sent(void) { nw_country_sent(&p, now + slept); }
int main(void) {
  assert(due(1)); assert(due(1)); sent();               /* the first always runs, also after a failed start */
  assert(!due(1) && p.held == 1 && due(0));             /* the switch acts at once */
  now += NW_COUNTRY_PERIOD_MS - 1; assert(!due(1)); now++; assert(due(1)); sent();
  slept += 8 * 3600000ULL; now += 300; assert(!due(1)); /* a night later: held although the period is over */
  now += NW_COUNTRY_WAKE_HOLD_MS - 1; assert(!due(1)); now++; assert(due(1)); sent();
  slept += 5000; now += 10; assert(!due(1));            /* short sleep */
  now += NW_COUNTRY_WAKE_HOLD_MS; assert(!due(1)); now += NW_COUNTRY_PERIOD_MS; assert(due(1)); sent();
  now += NW_COUNTRY_PERIOD_MS; slept += 60; assert(due(1)); /* clock jitter is no sleep */
  puts("PASS: country scan first run, period, hold after wake and switch"); return 0;
}
