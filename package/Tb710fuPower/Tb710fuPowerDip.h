// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_POWER_DIP_H
#define TB710FU_POWER_DIP_H
#include <stdint.h>

// While fast charging, the charger firmware drops its input for about a second and negotiates again.
// Reported as a disconnect, that starts the battery idle timer, which can put the tablet to sleep at once.
// A loss is therefore reported only after it has lasted kHoldNs. No I/O; the caller owns the clock and timer.
struct Tb710fuPowerDip {
    static constexpr uint64_t kHoldNs = 4000000000ull;
    bool reported;      // external power, as last reported
    bool losing;
    uint64_t lostNs;
    uint32_t hidden;    // losses that ended before they were reported

    // Returns whether this reading is to be kept from macOS for now.
    bool hide(bool known, bool external, uint64_t now)
    {
        if (!known) return losing && now - lostNs < kHoldNs;
        if (external) {
            if (losing) ++hidden;
            losing = false;
            reported = true;
            return false;
        }
        if (!reported) return false;
        if (!losing) {
            losing = true;
            lostNs = now;
        }
        if (now - lostNs < kHoldNs) return true;
        losing = reported = false;
        return false;
    }

    // Time until a hidden loss has to be reported, 0 when there is none. Only for a reading hide() kept back.
    uint64_t leftNs(uint64_t now) const
    {
        if (!losing) return 0;
        return now - lostNs < kHoldNs ? kHoldNs - (now - lostNs) : 1;
    }
};

#endif
