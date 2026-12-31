// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_CHARGE_AWAKE_H
#define TB710FU_CHARGE_AWAKE_H
#include <stdint.h>
#include "../Tb710fuPowerPolicy.h"

// kern.tb710fu_charge_awake: decides when the battery driver holds the CPU power assertion that keeps a
// charging tablet in dark wake. No I/O; the caller owns the assertion and the clock.
struct Tb710fuChargeAwake {
    enum Reason : uint32_t {
        Disabled, NoLink, NoPower, WeakSource, Full, Hot, Critical, NoReading, NotCharging,  // not held
        Charger, Grace                                                          // held
    };
    struct Input {
        bool external, sourceKnown, full, critical, chargeKnown, tempValid, charging;
        int type;       // POWER_SUPPLY_USB_TYPE
        int watts;      // input voltage times the source's current limit
        int percent;
        int tempDeciC;
    };
    static constexpr uint64_t kGraceNs = 60000000000ull;
    // A charger that does not charge must not keep the tablet awake.
    static constexpr uint64_t kIdleNs = 300000000000ull;
    // The age at which tb710fu_battery_temp_deci_c gives up on a reading.
    static constexpr uint64_t kTempMaxAgeNs = 180000000000ull;
    // A computer's port reads type 1, 5.1 V, 450 mA (2 W). 5 V at 1.5 A is 7 W or more.
    static constexpr int kTypeSdp = 1, kMinWatts = 7;
    // After full, charging has to fall this far before it counts again.
    static constexpr int kRearmPercent = 95;

    bool linkUp, sampled, external, critical, good;
    bool held, wasFull, wasHot, stalled;
    Reason reason;
    uint32_t holds;
    uint64_t lostNs, tempNs;  // when the charger was last seen to go away; last valid temperature
    uint64_t chargedNs;       // last seen charging, or the start of the wait for it

    void observe(const Input &in, uint64_t now)
    {
        linkUp = true;
        external = in.external;
        critical = in.critical;
        if (in.full) wasFull = true;
        else if (in.chargeKnown && in.percent <= kRearmPercent) wasFull = false;
        if (in.chargeKnown) sampled = true;
        if (in.tempValid) {
            tempNs = now;
            wasHot = in.tempDeciC > (wasHot ? TbPower::kBattSafetyClearDeciC : TbPower::kBattSafetyTripDeciC - 1);
        }
        // A skipped USB field says nothing about the source: keep the last verdict while power is present.
        const bool before = good;
        if (!in.external) good = false;
        else if (in.sourceKnown) good = in.type != kTypeSdp && in.watts >= kMinWatts;
        if (before && !good) lostNs = now;
        // A new plug starts the wait again; the short input drops must not, held or not.
        if (in.charging || (!held && good && !before && (!lostNs || now - lostNs >= kGraceNs))) {
            chargedNs = now;
            stalled = false;
        }
    }

    void linkLost()
    {
        linkUp = sampled = external = critical = good = false;
        tempNs = 0;
    }

    // Returns whether the assertion is to be held now.
    bool decide(bool enabled, uint64_t now)
    {
        if (!enabled) return set(false, Disabled);
        if (!linkUp) return set(false, NoLink);
        if (critical) return set(false, Critical);
        if (wasHot) return set(false, Hot);
        if (!good && !(held && now - lostNs < kGraceNs)) return set(false, external ? WeakSource : NoPower);
        if (wasFull) return set(false, Full);
        if (now - chargedNs >= kIdleNs) stalled = true;
        if (stalled) return set(false, NotCharging);
        if (!sampled || !tempNs || now - tempNs >= kTempMaxAgeNs) return set(false, NoReading);
        return set(true, good ? Charger : Grace);
    }

    // Time until the release after a power loss is due, 0 when none is pending.
    uint64_t graceLeftNs(uint64_t now) const
    {
        if (!held || reason != Grace) return 0;
        return now - lostNs < kGraceNs ? kGraceNs - (now - lostNs) : 1;
    }

    static const char *name(uint32_t reason)
    {
        static const char *const names[] = {"off", "no-link", "no-power", "weak-source", "full", "hot", "critical",
                                            "no-reading", "not-charging", "charger", "power-lost-grace"};
        return reason < sizeof(names) / sizeof(names[0]) ? names[reason] : "?";
    }

private:
    bool set(bool hold, Reason why)
    {
        if (hold && !held) ++holds;
        held = hold;
        reason = why;
        return hold;
    }
};

#endif
