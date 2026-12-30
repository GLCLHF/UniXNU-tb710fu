#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include "../src/nw_country_policy.h"
static struct nw_country_policy p; static uint64_t now = 20000, slept;
static int due(int enabled) { return nw_country_due(&p, enabled, now, now + slept); }
static void done(void) { nw_country_done(&p, now + slept); }
int main(void) {
  assert(due(1)); assert(due(1)); nw_country_sent(&p);  /* the first always runs, also after a failed start */
  assert(due(1)); done();                               /* without an answer it may run again */
  assert(!due(1) && p.held == 1 && due(0));             /* the switch acts at once */
  now += NW_COUNTRY_PERIOD_MS - 1; assert(!due(1)); now++; assert(due(1)); nw_country_sent(&p); done();
  slept += 8 * 3600000ULL; now += 300; assert(!due(1)); /* a night later: held although the period is over */
  now += NW_COUNTRY_WAKE_HOLD_MS - 1; assert(!due(1)); now++; assert(due(1)); nw_country_sent(&p);
  slept += 5000; now += 10; assert(!due(1));            /* the last one was cut short: only the wake holds */
  now += NW_COUNTRY_WAKE_HOLD_MS; assert(due(1)); nw_country_sent(&p); done();
  now += NW_COUNTRY_PERIOD_MS; slept += 60; assert(due(1)); /* clock jitter is no sleep */
  nw_country_sent(&p);
  unsigned runs = 0;                                    /* short wakes only: every ninth may run it */
  for (unsigned i = 0; i < 72; i++) {
    slept += 1200000; now += 5000;
    const int first = due(1); now += 3000; assert(due(1) == first);
    if (first) { runs++; assert(i % 9 == 8); nw_country_sent(&p); done(); }
  }
  assert(runs == 8);
  puts("PASS: country scan first run, period, answers, hold after wake, cap and switch"); return 0;
}
