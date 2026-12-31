// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/Tb710fuPower/Tb710fuChargeAwake.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using A = Tb710fuChargeAwake;
static constexpr uint64_t s = 1000000000ull;

// Values read on the tablet: a PD charger at 8.655 V, 2.2 A and a computer's port at 5.131 V, 450 mA.
static A::Input charger()
{
    return {.external = true, .sourceKnown = true, .full = false, .critical = false, .chargeKnown = true,
            .tempValid = true, .charging = true, .type = 6, .watts = 19, .percent = 42, .tempDeciC = 309};
}
static A::Input port() { A::Input in = charger(); in.type = 1; in.watts = 2; return in; }
static A::Input unplugged()
{
    A::Input in = charger();
    in.external = in.sourceKnown = in.charging = false;
    in.type = in.watts = 0;
    return in;
}
static bool step(A &a, const A::Input &in, uint64_t now, bool on = true)
{
    a.observe(in, now);
    return a.decide(on, now);
}
static A holding(uint64_t now)
{
    A a{};
    assert(step(a, charger(), now) && a.reason == A::Charger && a.holds == 1);
    return a;
}

int main()
{
    {   // Off: never held, whatever is attached.
        A a{};
        assert(!step(a, charger(), 1000 * s, false) && a.reason == A::Disabled && a.holds == 0);
    }
    {   // Nothing read yet.
        A a{};
        assert(!a.decide(true, 1000 * s) && a.reason == A::NoLink);
    }
    {   // Short contract drops do not end it, however old the last good reading was.
        A a = holding(1000 * s);
        for (uint64_t t = 1060 * s; t < 1660 * s; t += 40 * s) {
            assert(step(a, unplugged(), t) && a.reason == A::Grace);
            assert(a.graceLeftNs(t) == 60 * s);
            assert(step(a, charger(), t + 1 * s) && a.reason == A::Charger && a.graceLeftNs(t + 1 * s) == 0);
        }
        assert(a.holds == 1);
    }
    {   // A real loss releases after 60 s, counted from the loss, and further readings do not extend it.
        A a = holding(1000 * s);
        assert(step(a, unplugged(), 1055 * s));
        assert(step(a, unplugged(), 1100 * s) && a.graceLeftNs(1100 * s) == 15 * s);
        assert(a.decide(true, 1115 * s - 1));
        assert(!a.decide(true, 1115 * s) && a.reason == A::NoPower);
        // The grace period keeps a hold; it does not start one.
        assert(!step(a, unplugged(), 1116 * s));
        assert(step(a, charger(), 1200 * s) && a.holds == 2);
    }
    {   // Changing to a computer's port is a loss of the charger.
        A a = holding(1000 * s);
        assert(step(a, port(), 1010 * s) && a.reason == A::Grace);
        assert(!step(a, port(), 1070 * s) && a.reason == A::WeakSource);
    }
    {   // A computer's port alone never holds, also when the type or the wattage is misread.
        A a{};
        assert(!step(a, port(), 1000 * s) && a.reason == A::WeakSource);
        A::Input in = port();
        in.type = 0;
        assert(!step(a, in, 1001 * s));
        in = port();
        in.watts = 15;
        assert(!step(a, in, 1002 * s) && a.holds == 0);
    }
    {   // Smallest source that counts.
        A a{};
        A::Input in = charger();
        in.type = 5;
        in.watts = 6;
        assert(!step(a, in, 1000 * s));
        in.watts = 7;
        assert(step(a, in, 1001 * s));
    }
    {   // A skipped USB reading keeps the verdict, both ways.
        A a = holding(1000 * s);
        A::Input in = charger();
        in.sourceKnown = false;
        in.watts = 0;
        assert(step(a, in, 1060 * s) && a.reason == A::Charger);
        A b{};
        assert(!step(b, in, 1000 * s) && b.reason == A::WeakSource);
    }
    {   // Full releases at once and stays released until the charge has fallen.
        A a = holding(1000 * s);
        A::Input in = charger();
        in.full = true;
        in.percent = 100;
        assert(!step(a, in, 1010 * s) && a.reason == A::Full);
        in.full = false;
        in.percent = 96;
        assert(!step(a, in, 1020 * s) && a.reason == A::Full);
        in.percent = 95;
        assert(step(a, in, 1030 * s) && a.holds == 2);
    }
    {   // Hot battery: the thermal policy's 46.5 C trip and 44.0 C clear.
        A a = holding(1000 * s);
        A::Input in = charger();
        in.tempDeciC = 464;
        assert(step(a, in, 1010 * s));
        in.tempDeciC = 465;
        assert(!step(a, in, 1020 * s) && a.reason == A::Hot);
        in.tempDeciC = 441;
        assert(!step(a, in, 1030 * s) && a.reason == A::Hot);
        // A skipped reading does not clear it.
        in.tempValid = false;
        in.tempDeciC = 0;
        assert(!step(a, in, 1035 * s) && a.reason == A::Hot);
        in.tempValid = true;
        in.tempDeciC = 440;
        assert(step(a, in, 1040 * s));
        // Heat also ends the grace period.
        assert(step(a, unplugged(), 1050 * s));
        in = unplugged();
        in.tempDeciC = 500;
        assert(!step(a, in, 1051 * s) && a.reason == A::Hot);
    }
    {   // No temperature: never starts, and a hold ends when the last reading is 180 s old.
        A::Input in = charger();
        in.tempValid = false;
        A b{};
        assert(!step(b, in, 1000 * s) && b.reason == A::NoReading);
        A a = holding(1000 * s);
        assert(step(a, in, 1179 * s));
        assert(!step(a, in, 1180 * s) && a.reason == A::NoReading);
    }
    {   // No charge reading: never starts.
        A::Input in = charger();
        in.chargeKnown = false;
        A a{};
        assert(!step(a, in, 1000 * s) && a.reason == A::NoReading);
    }
    {   // Empty battery during the grace period.
        A a = holding(1000 * s);
        A::Input in = unplugged();
        in.critical = true;
        in.percent = 2;
        assert(!step(a, in, 1001 * s) && a.reason == A::Critical);
    }
    {   // Link loss releases at once, also in the grace period; only a new reading can hold again.
        A a = holding(1000 * s);
        a.linkLost();
        assert(!a.decide(true, 1001 * s) && a.reason == A::NoLink);
        assert(!a.decide(true, 1002 * s));
        assert(step(a, charger(), 1003 * s) && a.holds == 2);
        assert(step(a, unplugged(), 1004 * s));
        a.linkLost();
        assert(!a.decide(true, 1005 * s) && a.reason == A::NoLink);
    }
    {   // Power without charging: released after five minutes, also with input drops in between.
        A::Input in = charger();
        in.charging = false;
        A a = holding(1000 * s);
        assert(step(a, in, 1100 * s) && step(a, unplugged(), 1200 * s) && step(a, in, 1201 * s));
        assert(step(a, in, 1300 * s - 1));
        assert(!step(a, in, 1300 * s) && a.reason == A::NotCharging);
        for (uint64_t t = 1400 * s; t < 9000 * s; t += 120 * s)  // input drops after the release start no new hold
            assert(!step(a, unplugged(), t) && !step(a, in, t + 1 * s));
        assert(!step(a, in, 9000 * s) && a.holds == 1);
        assert(step(a, charger(), 9001 * s) && a.holds == 2);
        // A new plug gets the same time to start charging.
        A b{};
        assert(step(b, in, 2000 * s) && step(b, in, 2299 * s) && !step(b, in, 2300 * s));
        assert(!step(b, unplugged(), 2400 * s) && step(b, in, 2500 * s) && !step(b, in, 2800 * s));
    }
    {   // Switched off while held, and on again without a new reading.
        A a = holding(1000 * s);
        assert(!a.decide(false, 1001 * s) && a.reason == A::Disabled && a.graceLeftNs(1001 * s) == 0);
        assert(a.decide(true, 1002 * s) && a.reason == A::Charger && a.holds == 2);
        assert(step(a, unplugged(), 1003 * s));
        assert(!a.decide(false, 1004 * s));
        assert(!a.decide(true, 1005 * s) && a.reason == A::NoPower);
    }
    assert(!std::strcmp(A::name(A::Disabled), "off") && !std::strcmp(A::name(A::NoReading), "no-reading"));
    assert(!std::strcmp(A::name(A::Grace), "power-lost-grace") && !std::strcmp(A::name(99), "?"));
    std::puts("PASS charge-awake hold and release");
}
