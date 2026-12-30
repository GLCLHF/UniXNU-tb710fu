// SPDX-License-Identifier: BSD-2-Clause-Patent
// kern.tb710fu_wake_on_charger: edge, rate limit, trust and hold (Tb710fuStandby.h).
#include "../package/Tb710fuInput/Tb710fuStandby.h"
#include <cassert>
#include <cstdio>

using Wake = Tb710fuChargerWake;
using Hold = Tb710fuChargerHold;
static constexpr uint64_t hz = 19200000u, tick = hz / 8u, s = 1000000000ull;

static unsigned run(Wake &w, int power, unsigned samples, uint64_t &now)
{
    unsigned woke = 0;
    while (samples--) woke += w.sample(power, now += tick, hz);
    return woke;
}

int main()
{
    assert(Tb710fuTypec::kPpid == 0x72bu);
    assert(Tb710fuTypec::power(0x20) == 1 && Tb710fuTypec::power(0x29) == 1);
    assert(Tb710fuTypec::power(0x60) == 0);  // the tablet feeds an OTG device
    assert(Tb710fuTypec::power(0x01) == 0 && Tb710fuTypec::power(0x00) == 0);

    uint64_t now = 0;
    Wake w{};
    // Off: never wakes and counts nothing.
    w.begin(false, 0);
    assert(run(w, 1, 100, now) == 0 && run(w, -1, 100, now) == 0 && w.wakes == 0 && w.errors == 0);
    // Plugged before the sleep, or not known: no wake. Removal: no wake.
    w.begin(true, 1);
    assert(run(w, 1, 1000, now) == 0 && run(w, 0, 1000, now) == 0);
    w.begin(true, -1);
    assert(run(w, 1, 1000, now) == 0);
    // One wake per plug-in, on the second sample.
    w.begin(true, 0);
    assert(run(w, 0, 50, now) == 0 && !w.sample(1, now += tick, hz) && w.sample(1, now += tick, hz));
    assert(run(w, 1, 5000, now) == 0 && w.wakes == 1);
    // Back to sleep with the charger in; a hard reset shorter than 2 s is not a new plug-in.
    w.begin(true, 1);
    assert(run(w, 1, 10, now) == 0 && run(w, 0, 15, now) == 0 && run(w, 1, 50, now) == 0);
    assert(run(w, 0, 16, now) == 0 && run(w, 1, 50, now) == 1 && w.wakes == 2);
    // A single sample is noise, and a bus error breaks the pair.
    w.begin(true, 0);
    assert(run(w, 1, 1, now) == 0 && run(w, 0, 1, now) == 0 && run(w, 1, 1, now) == 0);
    assert(run(w, -1, 1, now) == 0 && run(w, 1, 1, now) == 0 && run(w, 0, 1, now) == 0);

    // A loose cable: three wakes in ten minutes, across sleeps, then again after the window.
    w = {};
    now = 5 * hz;
    unsigned woke = 0;
    for (unsigned i = 0; i < 100; ++i) {  // 100 plug-ins, 5 s apart
        w.begin(true, 0);
        woke += run(w, 0, 20, now) + run(w, 1, 20, now);
    }
    assert(woke == 3 && w.wakes == 3 && w.limited == 97);
    now += 600 * hz;
    w.begin(true, 0);
    assert(run(w, 1, 20, now) == 1);

    // A bus that stops answering ends the polling for this sleep only.
    w.begin(true, 0);
    assert(run(w, -1, 16, now) == 0 && !w.enabled && w.errors == 16 && run(w, 1, 20, now) == 0);
    w.begin(true, 0);
    assert(w.enabled);

    // Trust: only after agreement; lost after 5 s of disagreement; unknown changes nothing.
    Tb710fuChargerTrust t{};
    t.step(0, -1, 1 * s);
    t.step(-1, 0, 2 * s);
    assert(!t.trusted);
    t.step(0, 1, 3 * s);
    assert(!t.trusted);
    t.step(0, 0, 4 * s);
    assert(t.trusted);
    t.step(1, 0, 5 * s);
    t.step(1, 0, 9 * s);
    assert(t.trusted);
    t.step(1, 0, 10 * s);
    assert(!t.trusted && t.disagreements == 1);
    t.step(1, 1, 11 * s);
    assert(t.trusted);

    // Hold: 90 s at most, whatever the readings; 3 s without power ends it, a gap does not.
    Hold h{};
    h.begin(100 * s);
    assert(h.step(true, 1, 99 * s) == Hold::None && h.step(true, 0, 99 * s) == Hold::None);
    assert(h.step(true, 1, 189 * s) == Hold::None && h.step(true, 1, 190 * s) == Hold::Timeout);
    assert(h.step(true, -1, 190 * s) == Hold::Timeout && h.step(true, 0, 500 * s) == Hold::Timeout);
    h.begin(100 * s);
    assert(h.step(true, 0, 110 * s) == Hold::None && h.step(true, 0, 112 * s) == Hold::None);
    assert(h.step(true, 1, 112 * s) == Hold::None && h.step(true, 0, 114 * s) == Hold::None);
    assert(h.step(true, 0, 117 * s) == Hold::Unplugged);
    assert(h.step(false, 1, 101 * s) == Hold::SwitchedOff);
    std::puts("PASS charger wake edge, rate limit, trust and hold");
}
