/* Parser of the Apple80211 scan request channel lists (types 10 and 86). */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include "Tb710fuWifiScan.h"

static uint8_t *req;
static size_t size;
static int multi;
static struct nw_scan_want want;

static void put(size_t at, uint32_t v) { memcpy(req + at, &v, 4); }
static size_t list(void) { return multi ? 0x214 : 0x48; }
static void entry(unsigned i, uint32_t channel, uint32_t flags)
{
    put(list() + i * 12, 1); put(list() + i * 12 + 4, channel); put(list() + i * 12 + 8, flags);
}
/* Exact-size heap blocks let the address sanitizer catch any overrun. */
static void start(int multiple)
{
    free(req);
    multi = multiple; size = multiple ? 0x14e8 : 0x1598;
    req = calloc(1, size); assert(req);
    put(0, 1);
}
static void count(uint32_t n) { put(list() - 4, n); }
static int parse(void) { return tb710fu_scan_parse(req, size, multi, &want); }
static void full(void) { assert(!parse() && !want.channels && !want.names); }

int main(void)
{
    for (int m = 0; m < 2; m++) {
        start(m); full(); assert(want.requested == 0);            /* empty list */
        entry(0, 64, 0x12); count(1);
        assert(parse() && want.channels == 1 && want.mhz[0] == 5320 && want.requested == 1 && !want.names);
        entry(0, 1, 0xa); entry(1, 6, 0xa); entry(2, 11, 0xa); count(3);
        assert(parse() && want.channels == 3 && want.mhz[0] == 2412 && want.mhz[1] == 2437 && want.mhz[2] == 2462);
        entry(3, 6, 0xc); count(4);                               /* the same channel at another width */
        assert(parse() && want.channels == 3 && want.requested == 4);
        entry(3, 14, 0x8); assert(parse() && want.mhz[3] == 2484);
        entry(3, 177, 0x10); assert(parse() && want.mhz[3] == 5885);

        static const uint32_t bad[][2] = { {0, 0x8}, {15, 0x8}, {64, 0x8}, {6, 0x10}, {35, 0x10}, {178, 0x10},
            {37, 0x2000}, {64, 0x18}, {64, 0}, {0xffffffff, 0x10}, {0x80000040, 0x10} };
        for (unsigned i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) { entry(3, bad[i][0], bad[i][1]); full(); }
        entry(3, 64, 0x10); put(list() + 3 * 12, 2); full();      /* entry version */
        entry(3, 64, 0x10); assert(parse());
        put(0, 2); full(); put(0, 1);                             /* request version */

        static const uint32_t counts[] = { 0, 5, 401, 0x7fffffff, 0x80000000, 0xffffffff };
        for (unsigned i = 0; i < sizeof(counts) / sizeof(counts[0]); i++) { count(counts[i]); full(); }
        for (unsigned i = 0; i < 400; i++) entry(i, 64, 0x10);
        count(400); assert(parse() && want.channels == 1 && want.requested == 400);
        for (unsigned i = 0; i < 65; i++) entry(i, 36 + i, 0x10);
        count(64); assert(parse() && want.channels == 64);
        count(65); full();                                        /* more than the driver can hold */

        count(1); entry(0, 64, 0x10);
        static const size_t sizes[] = { 0, 4, 0x80, 0x204, 0x210, 0x14e7, 0x1597, 0x3c00 };
        for (unsigned i = 0; i < sizeof(sizes) / sizeof(sizes[0]); i++) {
            assert(!tb710fu_scan_parse(req, sizes[i], multi, &want) && !want.channels);
        }
        assert(!tb710fu_scan_parse(req, multi ? 0x1598 : 0x14e8, multi, &want));
        assert(!tb710fu_scan_parse(NULL, size, multi, &want));
    }
    /* Names: airportd lists the hidden network, then an empty wildcard slot. */
    start(1); entry(0, 64, 0x10); count(1);
    put(8, 2); put(0xc, 1); put(0x10, 7); memcpy(req + 0x14, "moshare", 7); put(0x34, 1);
    assert(parse() && want.names == 1 && want.name[0].length == 7 && !memcmp(want.name[0].bytes, "moshare", 7));
    put(0x10, 33); full(); put(0x10, 32); assert(parse() && want.name[0].length == 32);
    put(8, 11); full(); put(8, 0xffffffff); full();
    start(0); entry(0, 64, 0x10); count(1);
    put(0x10, 7); memcpy(req + 0x14, "moshare", 7);
    assert(parse() && want.names == 1 && !memcmp(want.name[0].bytes, "moshare", 7));
    put(0x10, 33); full();

    srand(1);
    for (unsigned i = 0; i < 200000; i++) {
        start(i & 1); entry(0, 64, 0x10); entry(1, 36, 0x10); count(2);
        for (unsigned j = 0; j < 4; j++) req[(unsigned)rand() % (list() + 24)] = (uint8_t)rand();
        if (parse()) {
            assert(want.channels && want.channels <= 64 && want.names <= 10);
            for (unsigned j = 0; j < want.channels; j++) assert(want.mhz[j] >= 2412 && want.mhz[j] <= 5885);
        } else assert(!want.channels && !want.names);
    }
    free(req);
    puts("PASS: scan request layouts, malformed lists, names and 200000 mutated requests");
    return 0;
}
