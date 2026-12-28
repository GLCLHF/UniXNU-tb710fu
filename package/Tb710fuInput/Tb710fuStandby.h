// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef TB710FU_STANDBY_H
#define TB710FU_STANDBY_H
#include <stdint.h>

// The key that put us to sleep may still be held. Wait for release, then
// require two consecutive pressed samples at 20 ms intervals. A failed
// observer transaction cannot be interpreted as a release or a press.
struct Tb710fuWakeFilter {
    bool released;
    bool previousDown;

    bool sample(bool valid, bool down)
    {
        if (!valid) {
            previousDown = false;
            return false;
        }
        if (!down) released = true;
        const bool wake = released && previousDown && down;
        previousDown = released && down;
        return wake;
    }
};

// Turns the debounced Hall state (1 closed, 0 open, -1 unknown) into clamshell
// messages. A cover that is closed when the driver starts is not reported until
// it has been seen open once: IOPMrootDomain sleeps on a closed lid as soon as
// booting completes. A short close is dropped, as before.
struct Tb710fuCoverPolicy {
    enum Action { None, Open, Close };
    static constexpr uint64_t kCloseDelayNs = 1500000000ull;
    uint64_t closeAtNs;

    // published: the last state sent to the root domain, -1 for none.
    Action step(int closed, int published, uint64_t nowNs)
    {
        if (closed != 1) {
            closeAtNs = 0;
            return closed == 0 && published != 0 ? Open : None;
        }
        if (published != 0) {
            closeAtNs = 0;
            return None;
        }
        if (!closeAtNs) closeAtNs = nowNs + kCloseDelayNs;
        if (nowNs < closeAtNs) return None;
        closeAtNs = 0;
        return Close;
    }
};

// One 32-byte record of the AOSS sleep statistics (Linux qcom_stats.c, "qcom,rpmh-stats").
struct Tb710fuRpmhRecord {
    uint32_t type, count;
    uint64_t entered, exited, accumulated;

    // The firmware names each record in ASCII ("aosd", "cxsd", "ddr").
    bool name(char out[5]) const
    {
        bool ended = false;
        for (unsigned i = 0; i < 4u; ++i) {
            const char c = static_cast<char>(type >> (8u * i));
            if (c == 0 || c == ' ') ended = true;
            else if (ended || c < 'a' || c > 'z') return false;
            out[i] = ended ? '\0' : c;
        }
        out[4] = '\0';
        return out[0] != '\0';
    }
};

#endif
