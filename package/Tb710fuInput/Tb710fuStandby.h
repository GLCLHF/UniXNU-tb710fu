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

// Power key as an interrupt: PMK8550 PON bit 7 -> SPMI arbiter summary -> PDC pin 1 -> SPI 481.
// Route: live.dts spmi@c42d000 interrupts-extended <pdc 1 4>, qcom,pdc-ranges <0 480 94>.
// Registers: Linux v6.12 spmi-pmic-arb.c (v7) and qcom-pdc.c.
struct Tb710fuKeyIrq {
    static constexpr uint32_t kIntid = 32u + 481u;
    static constexpr uint32_t kPdcPin = 1u;
    static constexpr uint32_t kPdcEnableBank = 0x10u, kPdcConfig = 0x110u, kPdcVersion = 0x1000u;
    static constexpr uint32_t kPdcVersion32 = 0x30200u;
    static constexpr uint32_t kPdcLevelHigh = 4u, kPdcTypeMask = 7u, kPdcEnable = 1u << 3;
    static constexpr uint32_t kAccEnable = 0x100u, kIrqStatus = 0x104u, kIrqClear = 0x108u;
    static constexpr uint32_t kIrqOwner = 1u << 24;
    static constexpr uint8_t kSetType = 0x11u, kPolarityHigh = 0x12u, kPolarityLow = 0x13u;
    static constexpr uint8_t kLatchedClear = 0x14u, kEnableSet = 0x15u;
    static constexpr uint8_t kKey = 1u << 7;

    template <class Io> static bool armPdc(Io &io, uint32_t pin, uint32_t type)
    {
        const uint32_t version = io.pdcRead(kPdcVersion);
        if (version == 0u || version == UINT32_MAX) return false;
        const uint32_t config = kPdcConfig + 4u * pin;
        const uint32_t value = (io.pdcRead(config) & ~kPdcTypeMask) | type;
        if (version >= kPdcVersion32) {
            io.pdcWrite(config, value | kPdcEnable);
        } else {
            const uint32_t bank = kPdcEnableBank + 4u * (pin / 32u);
            io.pdcWrite(config, value);
            io.pdcWrite(bank, io.pdcRead(bank) | 1u << (pin % 32u));
        }
        return true;
    }

    // Rising edge only, so releasing the key that started the sleep is not a wake.
    // Io: read8, write8 (0 on success), channelWrite, pdcRead, pdcWrite. Returns 0 or the failed step.
    template <class Io> static int arm(Io &io)
    {
        uint8_t type = 0, high = 0, low = 0, enabled = 0;
        if (io.read8(kSetType, &type)) return 1;
        if (io.read8(kPolarityHigh, &high)) return 2;
        if (io.read8(kPolarityLow, &low)) return 3;
        if (io.write8(kSetType, static_cast<uint8_t>(type | kKey))) return 4;
        if (io.write8(kPolarityHigh, static_cast<uint8_t>(high | kKey))) return 5;
        if (io.write8(kPolarityLow, static_cast<uint8_t>(low & ~kKey))) return 6;

        if (!armPdc(io, kPdcPin, kPdcLevelHigh)) return 7;

        io.channelWrite(kAccEnable, 1u);
        if (io.read8(kEnableSet, &enabled)) return 8;
        if (enabled & kKey) return 0;
        if (io.write8(kLatchedClear, kKey)) return 9;
        return io.write8(kEnableSet, kKey) ? 10 : 0;
    }
};

// Cover opening as an interrupt: GPIO66 rises -> PDC pin 109 -> SPI 624.
// Route: Linux pinctrl-sm8650.c sm8650_pdc_map {66, 109}; live.dts qcom,pdc-ranges <94 609 31>.
// TLMM only forwards the pin (msm_gpio_irq_reqres); its own summary interrupt stays off.
struct Tb710fuCoverIrq {
    static constexpr uint32_t kIntid = 32u + 624u;
    static constexpr uint32_t kPdcPin = 109u, kPdcEdgeRising = 6u;
    static constexpr uint32_t kIntrConfig = 8u, kWakePresent = 1u << 6, kWakeEnable = 1u << 7;

    // Io: pinRead, pinWrite, pdcRead, pdcWrite. Returns 0 or the failed step.
    template <class Io> static int arm(Io &io)
    {
        const uint32_t config = io.pinRead(kIntrConfig);
        if (config == UINT32_MAX || !(config & kWakePresent)) return 1;
        if (!Tb710fuKeyIrq::armPdc(io, kPdcPin, kPdcEdgeRising)) return 2;
        io.pinWrite(kIntrConfig, config | kWakeEnable);
        return (io.pinRead(kIntrConfig) & kWakeEnable) ? 0 : 3;
    }
};

// kern.tb710fu_wake_on_charger. Power is 1 external power, 0 none, -1 not readable.
// PM8550B Type-C block, SID 7 (live.dts qcom,pm8550b@7), base 0x2b00, MISC_STATUS 0x0b. Bits: Linux v6.12
// qcom_pmic_typec_port.c. Base and VBUS bit for PM8550B (PMIC model 71): this board's adsp.mbn,
// PmSchgTypec_GetVbusSinkStatus reads base | 0x0b with mask 0x20.
struct Tb710fuTypec {
    static constexpr uint32_t kPpid = 7u << 8 | 0x2bu;
    static constexpr uint8_t kMiscStatus = 0x0bu, kVbusDetect = 1u << 5, kSourceMode = 1u << 6;
    static int power(uint8_t misc) { return (misc & (kVbusDetect | kSourceMode)) == kVbusDetect ? 1 : 0; }
};

// The Type-C bit may end a sleep only while it agrees with what the battery manager reports.
struct Tb710fuChargerTrust {
    static constexpr uint64_t kDisagreeNs = 5000000000ull;
    bool trusted;
    uint64_t sinceNs;
    uint32_t disagreements;

    void step(int typec, int battery, uint64_t nowNs)
    {
        if (typec < 0 || battery < 0) return;
        if (typec == battery) {
            trusted = true;
            sinceNs = 0;
        } else if (!sinceNs) {
            sinceNs = nowNs;
        } else if (nowNs - sinceNs >= kDisagreeNs) {
            if (trusted || !disagreements) ++disagreements;
            trusted = false;
        }
    }
};

// One wake per plug-in, sampled at 8 Hz in the sleep wait. Power has to be gone for 2 s to count as
// unplugged: a PD hard reset removes VBUS for less. Removal never wakes.
struct Tb710fuChargerWake {
    static constexpr uint32_t kPresentSamples = 2u, kAbsentSamples = 16u;
    static constexpr uint32_t kMaxWakes = 3u;
    static constexpr uint64_t kWindowS = 600u;
    bool enabled;
    int plugged;  // -1 until the first reading
    uint32_t present, absent;
    uint64_t wokeAt[kMaxWakes];
    uint32_t wakes, limited, errors;

    void begin(bool on, int awakePower)
    {
        enabled = on;
        plugged = awakePower;
        present = absent = 0;
    }

    // now and hz: the system counter, which runs through sleep.
    bool sample(int power, uint64_t now, uint64_t hz)
    {
        if (!enabled) return false;
        if (power < 0) {
            ++errors;
            enabled = false;  // a hung bus must not slow the key poll again in this sleep
            return false;
        }
        if (plugged < 0) plugged = power;
        if (!power) {
            present = 0;
            if (absent < kAbsentSamples && ++absent == kAbsentSamples) plugged = 0;
            return false;
        }
        absent = 0;
        if (plugged) return false;
        if (++present < kPresentSamples) return false;
        plugged = 1;
        uint64_t &slot = wokeAt[wakes % kMaxWakes];
        if (wakes >= kMaxWakes && now - slot < kWindowS * hz) {
            ++limited;
            return false;
        }
        slot = now;
        ++wakes;
        return true;
    }
};

// How long the dark wake is kept for the charger handshake.
struct Tb710fuChargerHold {
    enum End : uint32_t { None, Timeout, Unplugged, FullWake, SwitchedOff, Slept };
    static constexpr uint64_t kHoldNs = 90000000000ull, kUnpluggedNs = 3000000000ull;
    uint64_t startNs, lostNs, limitNs;

    void begin(uint64_t nowNs, uint64_t leftNs)
    {
        startNs = nowNs;
        lostNs = 0;
        limitNs = leftNs < kHoldNs ? leftNs : kHoldNs;
    }

    End step(bool enabled, int power, uint64_t nowNs)
    {
        if (!enabled) return SwitchedOff;
        if (nowNs < startNs) return None;  // the caller read its clock before begin
        if (nowNs - startNs >= limitNs) return Timeout;
        if (power != 0) lostNs = 0;
        else if (!lostNs) lostNs = nowNs;
        else if (nowNs - lostNs >= kUnpluggedNs) return Unplugged;
        return None;
    }

    static const char *name(uint32_t end)
    {
        static const char *const names[] = {"none", "timeout", "unplugged", "full-wake", "switched-off", "slept"};
        return end < sizeof(names) / sizeof(names[0]) ? names[end] : "?";
    }
};

// Charger wakes since the last user wake (power key, cover, double tap): how many, and how long they kept
// the tablet awake in all, whoever held it. Only a user wake starts a new count.
struct Tb710fuChargerSession {
    static constexpr uint32_t kMaxWakes = 2u;
    static constexpr uint64_t kMaxAwakeNs = 180000000000ull, kAskNs = 60000000000ull;
    static constexpr uint32_t kCpu = 1u, kGraphics = 2u;  // kIOPMSystemCapability*
    enum Action { Stay, Ask, Blocked };
    uint32_t wakes, dark;  // dark: woken by a charger, no full wake yet
    uint32_t coverClosed;  // the cover was closed at some point of this dark wake
    uint32_t userAsked;    // power key, cover or double tap in this dark wake, and not switched off again
    uint64_t spentNs, sinceNs, askedNs;

    void reset() { wakes = 0; spentNs = 0; }
    bool canWake() const { return wakes < kMaxWakes && spentNs < kMaxAwakeNs; }

    // In the sleep wait.
    void start(bool closed)
    {
        ++wakes;
        coverClosed = closed;
        askedNs = 0;
        __atomic_store_n(&userAsked, 0u, __ATOMIC_RELAXED);
        __atomic_store_n(&sinceNs, 0ull, __ATOMIC_RELAXED);
        __atomic_store_n(&dark, 1u, __ATOMIC_RELEASE);
    }
    bool isDark() const { return __atomic_load_n(&dark, __ATOMIC_ACQUIRE) != 0u; }
    uint64_t awakeNs(uint64_t nowNs) const
    {
        const uint64_t since = __atomic_load_n(&sinceNs, __ATOMIC_ACQUIRE);
        return spentNs + (since && nowNs > since ? nowNs - since : 0u);
    }
    uint64_t leftNs() const { return spentNs < kMaxAwakeNs ? kMaxAwakeNs - spentNs : 0u; }

    void userWake() { if (isDark()) __atomic_store_n(&userAsked, 1u, __ATOMIC_RELEASE); }
    void userOff() { __atomic_store_n(&userAsked, 0u, __ATOMIC_RELEASE); }
    // The user wants the tablet on but the full wake has not come: the panel stays on, and if the system
    // sleeps all the same, that sleep ends at once.
    bool userWaiting() const { return isDark() && __atomic_load_n(&userAsked, __ATOMIC_ACQUIRE) != 0u; }

    // The cover opened in this dark wake, whether or not the key thread has seen it.
    bool coverOpened(bool pinClosed) const { return isDark() && coverClosed && !pinClosed; }
    // Whether the next sleep wait must watch for an open cover: a missed opening then ends it at once.
    bool watchCover(bool pinClosed) const { return pinClosed || coverOpened(pinClosed); }

    // Past the cap with nothing of ours holding the system up. Another CPU assertion refuses every sleep
    // request, except during a thermal warning (hot); without one the root domain may have dropped a cancelled sleep.
    Action pastCap(bool ownHold, bool otherHold, bool hot, bool user, uint64_t nowNs)
    {
        if (!isDark() || awakeNs(nowNs) < kMaxAwakeNs || ownHold || user) return Stay;
        if (otherHold && !hot) return Blocked;
        if (askedNs && nowNs - askedNs < kAskNs) return Stay;
        askedNs = nowNs;
        return Ask;
    }

    // A capability change about to happen. Io: endHold(End), quiesce(panelOff), slept().
    // Returns whether the system is waking from sleep.
    template <class Io> bool change(Io &io, uint32_t from, uint32_t to, bool pinClosed, uint64_t nowNs)
    {
        if ((from & kCpu) && !(to & kCpu)) {
            io.endHold(Tb710fuChargerHold::Slept);
            const uint64_t total = awakeNs(nowNs);
            __atomic_store_n(&sinceNs, 0ull, __ATOMIC_RELEASE);  // first: the key thread must not count twice
            spentNs = total;
            // General clients get no WillSleep when a dark wake goes back to sleep.
            if (isDark()) io.quiesce(!coverOpened(pinClosed) && !userWaiting());
            io.slept();
            return false;
        }
        const bool waking = !(from & kCpu) && (to & kCpu);
        if (waking && isDark()) __atomic_store_n(&sinceNs, nowNs, __ATOMIC_RELEASE);
        if (!(from & kGraphics) && (to & kGraphics) && __atomic_exchange_n(&dark, 0u, __ATOMIC_ACQ_REL))
            io.endHold(Tb710fuChargerHold::FullWake);
        return waking;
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
