// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cstdio>
#include <cstdlib>
#include "../package/Tb710fuPower/Tb710fuPowerDip.h"
#define CHECK(x) do { if (!(x)) { std::printf("FAIL line %d: %s\n", __LINE__, #x); std::exit(1); } } while (0)

int main()
{
    constexpr uint64_t s = 1000000000ull;
    Tb710fuPowerDip d = {};
    CHECK(!d.hide(true, false, 1 * s) && !d.leftNs(1 * s));       // on battery from the start
    CHECK(!d.hide(true, true, 2 * s));
    CHECK(d.hide(true, false, 10 * s) && d.leftNs(10 * s) == 4 * s);
    CHECK(d.hide(false, false, 10 * s + 1));                      // an unknown reading reports no loss either
    CHECK(!d.hide(true, true, 11 * s) && d.hidden == 1 && !d.leftNs(11 * s));
    CHECK(d.hide(true, false, 20 * s) && d.hide(true, false, 24 * s - 1));
    CHECK(d.leftNs(25 * s) == 1);
    CHECK(!d.hide(true, false, 24 * s) && !d.reported);           // a real unplug, reported once
    CHECK(!d.hide(true, false, 25 * s) && !d.leftNs(25 * s) && d.hidden == 1);
    CHECK(!d.hide(false, false, 26 * s));
    CHECK(!d.hide(true, true, 30 * s) && d.hide(true, false, 31 * s)); // plugged in again
    CHECK(!d.hide(false, false, 36 * s));                         // unknown for too long is passed on
    CHECK(!d.hide(true, false, 36 * s) && !d.reported);
    std::puts("PASS: short losses hidden, real unplug reported, unknown readings");
}
