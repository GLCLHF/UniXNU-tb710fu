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

using Session = Tb710fuChargerSession;
static constexpr uint32_t kSleep = 0, kDark = Session::kCpu | 8u, kFull = kDark | Session::kGraphics | 4u;

struct Io {
    unsigned held = 0, ends = 0, quiesced = 0, panelOff = 0, sleeps = 0;
    Hold::End end = Hold::None;
    void endHold(Hold::End e) { if (held) { held = 0; ++ends; end = e; } }
    void quiesce(bool off) { ++quiesced; panelOff += off; }
    void slept() { ++sleeps; }
};

static void capability()
{
    Session c{};
    Io io;
    // An ordinary sleep and wake: only the trace mark.
    assert(!c.change(io, kFull, kDark, false, 1 * s) && !c.change(io, kDark, kSleep, false, 2 * s));
    assert(io.sleeps == 1 && !io.quiesced && !io.ends);
    assert(c.change(io, kSleep, kDark, false, 9 * s) && !c.change(io, kDark, kFull, false, 10 * s));
    assert(!io.ends && c.awakeNs(100 * s) == 0);
    // Charger wake, back to sleep: the hold ends and the missing WillSleep work is done, once.
    c.start(true);
    assert(c.change(io, kSleep, kDark, true, 20 * s));
    io.held = 1;
    assert(!c.change(io, kDark, kSleep, true, 50 * s));
    assert(io.end == Hold::Slept && io.quiesced == 1 && io.panelOff == 1 && io.sleeps == 2 && c.spentNs == 30 * s);
    assert(c.awakeNs(500 * s) == 30 * s);  // time asleep does not count
    // Charger wake that becomes a full wake: the next WillSleep is delivered, so nothing is repeated.
    c.start(true);
    assert(c.change(io, kSleep, kDark, true, 100 * s));
    io.held = 1;
    assert(!c.change(io, kDark, kFull, false, 110 * s) && io.end == Hold::FullWake && !c.isDark());
    assert(!c.change(io, kFull, kDark, false, 120 * s) && !c.change(io, kDark, kSleep, false, 121 * s));
    assert(io.quiesced == 1 && io.sleeps == 3);
}

static void cap()
{
    Session c{};
    Io io;
    c.start(true);
    c.change(io, kSleep, kDark, true, 100 * s);
    assert(c.pastCap(false, false, false, false, 279 * s) == Session::Stay);
    assert(c.pastCap(true, false, false, false, 280 * s) == Session::Stay);
    assert(c.pastCap(false, false, false, true, 280 * s) == Session::Stay);
    assert(c.pastCap(false, true, false, false, 280 * s) == Session::Blocked);
    // Another assertion does not block a sleep request during a thermal warning; the user still does.
    assert(c.pastCap(false, true, true, true, 280 * s) == Session::Stay);
    {
        Session hot = c;
        assert(hot.pastCap(false, true, true, false, 280 * s) == Session::Ask);
        assert(hot.pastCap(false, true, true, false, 339 * s) == Session::Stay);
        assert(hot.pastCap(false, true, true, false, 340 * s) == Session::Ask);
        assert(hot.pastCap(true, true, true, false, 900 * s) == Session::Stay);
    }
    assert(c.pastCap(false, false, false, false, 281 * s) == Session::Ask);
    assert(c.pastCap(false, false, false, false, 340 * s) == Session::Stay);
    assert(c.pastCap(false, false, false, false, 341 * s) == Session::Ask);
    // Kept up for an hour by someone else: no further charger wake until the user wakes the tablet.
    c.change(io, kDark, kSleep, true, 3700 * s);
    assert(c.spentNs == 3600 * s && c.leftNs() == 0 && !c.canWake());
    c.reset();
    assert(c.canWake() && c.leftNs() == Session::kMaxAwakeNs);
    // The total runs across wakes.
    c.start(true); c.change(io, kSleep, kDark, true, 4000 * s); c.change(io, kDark, kSleep, true, 4150 * s);
    assert(c.canWake() && c.leftNs() == 30 * s);
    c.start(true); c.change(io, kSleep, kDark, true, 4200 * s);
    assert(c.pastCap(false, false, false, false, 4229 * s) == Session::Stay);
    assert(c.pastCap(false, false, false, false, 4230 * s) == Session::Ask);
}

static void cover()
{
    Session c{};
    Io io;
    c.start(true);
    c.change(io, kSleep, kDark, true, 10 * s);
    // It opens as the hold ends: the panel is left alone and the next wait still watches for an open cover.
    c.change(io, kDark, kSleep, false, 100 * s);
    assert(io.quiesced == 1 && io.panelOff == 0 && c.coverOpened(false) && c.watchCover(false));
    // Still closed: as before.
    assert(!c.coverOpened(true) && c.watchCover(true));
    // Woken with the cover already open: an open cover is not news and must not end the next sleep.
    c.start(false);
    c.change(io, kDark, kSleep, false, 110 * s);
    assert(io.panelOff == 1 && !c.watchCover(false));
    // It was closed and opened again during that dark wake.
    c.coverClosed = 1;
    assert(c.watchCover(false));
    // No charger wake: only the pin decides.
    c.dark = 0;
    assert(!c.watchCover(false) && c.watchCover(true));
}

// A power key press or double tap while the dark wake ends.
static void user()
{
    Session c{};
    Io io;
    c.userWake();  // awake: nothing to wait for, so the next sleep is not ended
    assert(!c.userWaiting());
    c.start(true);
    c.change(io, kSleep, kDark, true, 10 * s);
    assert(!c.userWaiting());
    c.userWake();
    c.change(io, kDark, kSleep, true, 100 * s);
    assert(io.quiesced == 1 && io.panelOff == 0 && c.userWaiting());
    // It comes after the panel went off, before the sleep wait.
    c.start(true);
    assert(!c.userWaiting());
    c.change(io, kDark, kSleep, true, 200 * s);
    assert(io.panelOff == 1);
    c.userWake();
    assert(c.userWaiting());
    // Switched off again by the key or the cover: sleep as usual.
    c.start(true);
    c.userWake();
    c.userOff();
    c.change(io, kDark, kSleep, true, 300 * s);
    assert(io.panelOff == 2 && !c.userWaiting());
    // The full wake came: a later sleep is an ordinary one.
    c.start(true);
    c.userWake();
    c.change(io, kDark, kFull, true, 400 * s);
    assert(!c.userWaiting());
    // A key held when the dark wake ends counts; the one that started an ordinary sleep does not.
    Tb710fuWakeFilter held{}, ordinary{};
    held.released = true;
    assert(!held.sample(true, true) && held.sample(true, true));
    assert(!ordinary.sample(true, true) && !ordinary.sample(true, true));
}

// VBUS drops for 3 s every 210 s for 8 hours, as the driver runs it: begin, sample, wake, 90 s, sleep.
static void flapping()
{
    Session c{};
    Wake w{};
    Io io;
    uint64_t now = 0, awake = 0;
    unsigned woke = 0;
    const uint64_t end = 8 * 3600 * hz;
    w.begin(c.canWake(), 1);
    while (now < end) {
        now += tick;
        const uint64_t phase = now % (210 * hz);
        if (!w.sample(phase < 3 * hz ? 0 : 1, now, hz)) continue;
        ++woke;
        c.start(true);
        const uint64_t ns = now / hz * s;
        c.change(io, kSleep, kDark, true, ns);
        const uint64_t hold = c.leftNs() < Hold::kHoldNs ? c.leftNs() : Hold::kHoldNs;
        c.change(io, kDark, kSleep, true, ns + hold);
        now += hold / s * hz;
        awake += hold;
        w.begin(c.canWake(), 1);
    }
    assert(woke == Session::kMaxWakes && awake <= Session::kMaxAwakeNs);
    std::printf("flapping: %u wakes, %llu s awake in 8 h\n", woke, (unsigned long long)(awake / s));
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

    // One failed read ends the polling for this sleep only.
    w.begin(true, 0);
    assert(run(w, -1, 1, now) == 0 && !w.enabled && w.errors == 1 && run(w, 1, 20, now) == 0);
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
    h.begin(100 * s, 180 * s);
    assert(h.step(true, 1, 99 * s) == Hold::None && h.step(true, 0, 99 * s) == Hold::None);
    assert(h.step(true, 1, 189 * s) == Hold::None && h.step(true, 1, 190 * s) == Hold::Timeout);
    assert(h.step(true, -1, 190 * s) == Hold::Timeout && h.step(true, 0, 500 * s) == Hold::Timeout);
    h.begin(100 * s, 180 * s);
    assert(h.step(true, 0, 110 * s) == Hold::None && h.step(true, 0, 112 * s) == Hold::None);
    assert(h.step(true, 1, 112 * s) == Hold::None && h.step(true, 0, 114 * s) == Hold::None);
    assert(h.step(true, 0, 117 * s) == Hold::Unplugged);
    assert(h.step(false, 1, 101 * s) == Hold::SwitchedOff);
    // The hold never outlasts what is left of the total.
    h.begin(100 * s, 20 * s);
    assert(h.step(true, 1, 119 * s) == Hold::None && h.step(true, 1, 120 * s) == Hold::Timeout);
    capability();
    cap();
    cover();
    user();
    flapping();
    std::puts("PASS charger wake edge, rate limit, trust and hold");
}
