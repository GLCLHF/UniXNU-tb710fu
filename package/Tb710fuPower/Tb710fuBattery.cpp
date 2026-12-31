// SPDX-License-Identifier: BSD-2-Clause-Patent
// The battery as macOS reads it (boot argument battery=1): an IOPMPowerSource whose values come from the battery
// manager the audio DSP runs over PMIC GLINK (Tb710fuBattmgr.c). powerd finds every IOPMPowerSource, reads
// CurrentCapacity/MaxCapacity, IsCharging, ExternalConnected, voltage, amperage and AdapterDetails and listens for
// the status change message updateStatus sends; the menu bar, the lock screen's charging state and Settings >
// Battery follow from that.
//
// Design: everything runs on the service's work loop. The transport's callbacks only copy a message into a small
// ring and signal an IOInterruptEventSource (no provider: a software event), so its thread never waits for this
// driver. One request is in flight at a time; a 2 s timer gives up on an unanswered one. Battery notifications
// start a refresh at once, and a 60 s timer refreshes in any case (the fields that hardly change, every tenth
// time). Charging itself is the DSP firmware's; the only write is the input current limit on a computer's USB port,
// and only when the boot argument usb-sdp-ma asks for it.
//
// The transport is a separate subsystem (Tb710fuPowerLink.h). Without it the driver prints one line saying so and
// does not register: a power source with no readings would read as an empty battery.
#include <IOKit/IOLib.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOInterruptEventSource.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <kern/clock.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include "QcomUcsi.h"
#include "QcomAltmode.h"
#include "Tb710fuChargeAwake.h"
#include "Tb710fuPowerDip.h"
extern "C" {
#include "Tb710fuBattmgr.h"
#include "Tb710fuPowerLink.h"
void tb710fu_smc_publish(void);
void tb710fu_smc_update(bool present, bool external, int32_t voltage_mv);
}

extern "C" Tb710fuPowerLink *tb710fu_power_link_acquire(const char *, uint32_t, uint32_t,
                                                        const Tb710fuPowerLinkClient *, void *) __attribute__((weak_import));
extern "C" int tb710fu_power_link_send(Tb710fuPowerLink *, const void *, uint32_t) __attribute__((weak_import));
extern "C" int tb710fu_adsp_has_fatal(void) __attribute__((weak_import));
extern "C" void tb710fu_otg_ucsi_update(int connected, int usb, int partner, uint32_t status) __attribute__((weak_import));
extern "C" void tb710fu_dp_altmode_update(uint8_t port, uint8_t orientation, uint8_t mux_ctrl,
                                          uint16_t svid, uint8_t pin_assignment,
                                          uint8_t hpd_state, uint8_t hpd_irq) __attribute__((weak_import));

// [0] stage (1 class up, 2 channel registered, 3 channel up, 4 published; negative: the step that failed),
// [1] percent (-1 unknown), [2] mV, [3] mA, [4] temperature (raw hundredths), [5] flags (bit 0 present, 1 external, 2 charging,
// 3 full, 4 notifications enabled), [6] refresh cycles, [7] answers, [8] timeouts | errors << 16,
// [9] notifications, [10] USB type (raw), [11] full mAh, [12] design mAh, [13] cycles,
// [14] messages dropped (ring full) | ignored << 16, [15] send refusals
extern "C" {volatile int32_t native_battery_stats[16];}
// [0] capacity property (hundredths of a percent), [1..4] reserved, [5] temperature property, [6] current property
// (uA, discharge positive), [7] valid field bits, [8] the field the last timeout skipped (-1 none), [9] charge
// control limit (uA)
extern "C" {volatile int32_t native_battery_raw[10];}

namespace {
constexpr uint32_t kRequestMs = 2000, kRefreshMs = 60000, kSlowEvery = 10, kRing = 16, kMessage = 560;
constexpr char kChannel[] = "PMIC_RTR_ADSP_APPS";
static_assert(kMessage >= QCOM_UCSI_MAX_MESSAGE, "GLINK intents must hold UCSI 2.x");

struct PowerSample {
    Tb710fuBatterySnapshot readings;
    uint32_t valid;
    uint32_t cycle;
    uint64_t time;
};

IOSimpleLock *gPowerSampleLock;
PowerSample gPowerSample;
// Latest valid battery temp in deci-C (0.1 C), or -1 if unknown/stale.
// Tb710fuBatterySnapshot::temperature is in centi-C (0.01 C, e.g. 3520 = 35.20 C).
volatile int32_t gBatteryTempDeciC = -1;
volatile uint64_t gBatteryTempMach = 0;

struct PdTraceEntry {
    uint64_t wall_s;
    uint32_t uptime_s;
    int32_t usb_mv, usb_ma, usb_max_ma, limit_ma, bat_ma;
    int16_t pct;
    int8_t ext, chg, adap, susp;
    uint32_t ucsi_st, ucsi_rdo;
    char mark[16];  // empty for a reading, else "sleep" or the wake reason
};
constexpr unsigned kPdTraceSize = 128u;
PdTraceEntry gPdTrace[kPdTraceSize];
unsigned gPdTraceHead = 0u, gPdTraceCount = 0u;

uint32_t uptimeS()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return static_cast<uint32_t>(ns / 1000000000ULL);
}

uint64_t wallS()
{
    clock_sec_t sec = 0;
    clock_usec_t usec = 0;
    clock_get_calendar_microtime(&sec, &usec);
    return sec;
}

void appendPdTraceLocked(const PdTraceEntry &entry)
{
    gPdTrace[gPdTraceHead] = entry;
    gPdTraceHead = (gPdTraceHead + 1u) % kPdTraceSize;
    if (gPdTraceCount < kPdTraceSize) ++gPdTraceCount;
}

void recordPdTraceLocked(const Tb710fuBatterySnapshot &s, uint32_t ucsi_st, uint32_t ucsi_rdo, uint64_t wall)
{
    PdTraceEntry e = {};
    e.wall_s = wall; e.uptime_s = uptimeS();
    e.usb_mv = s.adapter_mv; e.usb_ma = s.adapter_ma; e.bat_ma = s.current_ma;
    e.usb_max_ma = s.usb_max_ua >= 0 ? s.usb_max_ua / 1000 : -1; e.limit_ma = s.ctrl_limit_ua / 1000;
    e.pct = static_cast<int16_t>(s.percent); e.ext = s.external ? 1 : 0; e.chg = s.charging ? 1 : 0;
    e.adap = static_cast<int8_t>(s.adapter_type); e.susp = static_cast<int8_t>(s.input_suspended);
    e.ucsi_st = ucsi_st; e.ucsi_rdo = ucsi_rdo;
    if (gPdTraceCount > 0u) {
        const auto &prev = gPdTrace[(gPdTraceHead + kPdTraceSize - 1u) % kPdTraceSize];
        if (!prev.mark[0] && prev.ext == e.ext && prev.chg == e.chg && prev.adap == e.adap && prev.susp == e.susp &&
            prev.ucsi_st == ucsi_st && prev.ucsi_rdo == ucsi_rdo && prev.usb_mv / 1000 == e.usb_mv / 1000 &&
            prev.limit_ma == e.limit_ma && prev.usb_max_ma == e.usb_max_ma &&
            (e.uptime_s - prev.uptime_s) < 60u) return;
    }
    appendPdTraceLocked(e);
}

// The newest `max` entries, oldest first.
unsigned copyPdTrace(PdTraceEntry *out, unsigned max)
{
    IOSimpleLock *lock = __atomic_load_n(&gPowerSampleLock, __ATOMIC_ACQUIRE);
    if (!lock) return 0;
    IOSimpleLockLock(lock);
    const unsigned count = gPdTraceCount < max ? gPdTraceCount : max;
    for (unsigned i = 0u; i < count; ++i) out[i] = gPdTrace[(gPdTraceHead + kPdTraceSize - count + i) % kPdTraceSize];
    IOSimpleLockUnlock(lock);
    return count;
}

int formatPdTrace(const PdTraceEntry &e, char *out, size_t size)
{
    if (e.mark[0]) return snprintf(out, size, "wall=%llu t=%us mark=%s", e.wall_s, e.uptime_s, e.mark);
    return snprintf(out, size,
        "wall=%llu t=%us ext=%d chg=%d adap=%d susp=%d usb=%dmV/%dmA max=%dmA limit=%dmA bat=%dmA pct=%d ucsi=%08x rdo=%08x",
        e.wall_s, e.uptime_s, e.ext, e.chg, e.adap, e.susp, e.usb_mv, e.usb_ma, e.usb_max_ma, e.limit_ma, e.bat_ma,
        e.pct, e.ucsi_st, e.ucsi_rdo);
}

int chargeTraceSysctl(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    const size_t bytes = kPdTraceSize * sizeof(PdTraceEntry);
    auto *entries = static_cast<PdTraceEntry *>(IOMallocData(bytes));
    if (!entries) return ENOMEM;
    const unsigned count = copyPdTrace(entries, kPdTraceSize);
    int error = 0;
    for (unsigned i = 0u; i < count && !error; ++i) {
        char line[256];
        int length = formatPdTrace(entries[i], line, sizeof(line) - 1u);
        if (length < 0) continue;
        if (length > static_cast<int>(sizeof(line)) - 2) length = static_cast<int>(sizeof(line)) - 2;
        line[length++] = '\n';
        error = SYSCTL_OUT(req, line, static_cast<size_t>(length));
    }
    IOFreeData(entries, bytes);
    return error ? error : SYSCTL_OUT(req, "", 1);
}

struct sysctl_oid gChargeTraceOid;

void registerChargeTrace()
{
    auto &oid = gChargeTraceOid;
    oid.oid_parent = &sysctl__kern_children;
    oid.oid_number = OID_AUTO;
    oid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    oid.oid_name = "tb710fu_charge_trace";
    oid.oid_handler = chargeTraceSysctl;
    oid.oid_fmt = "A";
    oid.oid_descr = "TB710FU charger readings on change, with sleep and wake marks";
    oid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&oid);
}

// kern.tb710fu_charge_awake. The assertion changes only on the battery's work loop; the rest is for the readers.
int32_t gAwakeMode;
uint32_t gAwakeHeld, gAwakeReason, gAwakeHolds, gAwakeHeldS;

uint64_t uptimeNs()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

bool hasSampleFields(uint32_t valid, uint32_t fields)
{
    return (valid & fields) == fields;
}

// One line per boot describing what the ADT says about the path this driver needs. Read-only.
void survey()
{
    DTEntry glink = nullptr, charger = nullptr;
    if (SecureDTLookupEntry(nullptr, "/soc/qcom,pmic_glink", &glink) != kSuccess || !glink) {
        printf("TB710FU battery: ADT has no /soc/qcom,pmic_glink; the DSP battery channel is not described\n");
        return;
    }
    const void *value = nullptr; unsigned size = 0;
    const char *channel = "-";
    if (SecureDTGetProperty(glink, "qcom,pmic-glink-channel", &value, &size) == kSuccess && value && size) {
        channel = static_cast<const char *>(value);
    }
    const char *domain = "-";
    if (SecureDTGetProperty(glink, "qcom,protection-domain", &value, &size) == kSuccess && value && size) {
        domain = static_cast<const char *>(value);
    }
    const bool hasCharger = SecureDTLookupEntry(glink, "qcom,battery_charger", &charger) == kSuccess && charger;
    printf("TB710FU battery: ADT pmic-glink channel=%s protection=%s battery-charger=%u\n",
           channel, domain, hasCharger ? 1u : 0u);
}
}

class Tb710fuBattery : public IOPMPowerSource {
    OSDeclareDefaultStructors(Tb710fuBattery)
    IOWorkLoop *loop = nullptr;
    IOTimerEventSource *request = nullptr, *refresh = nullptr;
    IOTimerEventSource *ucsiTimer = nullptr, *awakeTimer = nullptr, *dipTimer = nullptr;
    IOInterruptEventSource *inbox = nullptr;
    IOSimpleLock *ringLock = nullptr;
    struct {uint32_t length; uint8_t data[kMessage];} ring[kRing];
    uint32_t ringHead = 0, ringCount = 0;
    volatile uint32_t channelUp = 0, channelChanged = 0, channelLost = 0;
    bool wasUp = false, published = false, serialPublished = false;
    int rootAcSent = -1;
    struct LastNotified {
        bool valid;
        int present, external, charging, fully_charged, warn, critical, percent, adapter_type;
        uint64_t time_ns;
    } lastNotified = {};
    uint32_t refreshes = 0;
    Tb710fuBattmgr bm;
    Tb710fuChargeKeeper keeper = {};
    QcomUcsi ucsi = {};
    QcomAltmode altmode = {};
    uint32_t ucsiPending = 0;
    bool ucsiEnabled = true;
    uint32_t sdpLimit = 0;
    Tb710fuPowerLink *link = nullptr;
    Tb710fuChargeAwake awake = {};
    Tb710fuPowerDip dip = {};
    IOPMDriverAssertionID awakeAssertion = kIOPMUndefinedDriverAssertionID;
    uint64_t awakeSinceNs = 0, awakeTotalNs = 0;

    static void linkState(void *context, int up) {
        Tb710fuBattery *self = static_cast<Tb710fuBattery *>(context);
        if (!up) {
            IOSimpleLockLock(self->ringLock);
            self->ringHead = self->ringCount = 0;
            IOSimpleLockUnlock(self->ringLock);
            __atomic_store_n(&self->channelLost, 1u, __ATOMIC_RELEASE);
        }
        __atomic_store_n(&self->channelUp, up ? 1u : 0u, __ATOMIC_RELEASE);
        __atomic_store_n(&self->channelChanged, 1u, __ATOMIC_RELEASE);
        self->inbox->interruptOccurred(nullptr, nullptr, 0);
    }
    static void linkReceive(void *context, const uint8_t *data, uint32_t length) {
        Tb710fuBattery *self = static_cast<Tb710fuBattery *>(context);
        IOSimpleLockLock(self->ringLock);
        if (self->ringCount < kRing && length <= kMessage) {
            auto &slot = self->ring[(self->ringHead + self->ringCount) % kRing];
            memcpy(slot.data, data, length);
            slot.length = length;
            self->ringCount++;
        } else {
            native_battery_stats[14] = native_battery_stats[14] + 1;
        }
        IOSimpleLockUnlock(self->ringLock);
        self->inbox->interruptOccurred(nullptr, nullptr, 0);
    }

    void pump() {
        if (!wasUp || !link) return;
        uint8_t out[TB710FU_BATTMGR_REQUEST_BYTES];
        const uint32_t n = tb710fu_battmgr_next(&bm, out);
        if (!n) return;
        if (tb710fu_power_link_send(link, out, n)) native_battery_stats[15] = native_battery_stats[15] + 1;  // the timer skips the field
        request->setTimeoutMS(kRequestMs);
    }
    void reportUcsi() {
        setProperty("Tb710fuUcsiState", static_cast<uint64_t>(ucsi.state), 32);
        setProperty("Tb710fuUcsiVersion", ucsi.version, 32);
        setProperty("Tb710fuUcsiStatusValid", ucsi.status_valid ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("Tb710fuUcsiStatus", ucsi.status_valid ? ucsi.status : 0, 32);
        setProperty("Tb710fuUcsiRDO", ucsi.status_valid ? ucsi.rdo : 0, 32);
    }
    void sendUcsi(const uint8_t *data, uint32_t length) {
        if (length && !tb710fu_power_link_send(link, data, length)) {
            ucsiPending = ucsi_get32(data + 8);
            ucsiTimer->setTimeoutMS(5000);
        } else if (length) {
            ucsi.state = kUcsiFailed;
            ucsi.status_valid = 0;
        } else if (ucsi.polling && ucsi.state != kUcsiFailed) {
            ucsiTimer->setTimeoutMS(kUcsiPollMs);
        }
        reportUcsi();
    }
    void receiveUcsi(const uint8_t *data, uint32_t length) {
        if (!wasUp || !ucsiEnabled || length < 12 || ucsi.state == kUcsiFailed) return;
        const uint32_t opcode = ucsi_get32(data + 8);
        if (opcode == kUcsiOpNotify) {
            // Outstanding commands already read CCI, and the PPM keeps connector changes latched until ACK.
            if (ucsiPending || ucsi.polling || ucsi.state != kUcsiReady) return;
        } else {
            if (!ucsiPending || opcode != ucsiPending) return;
            if (opcode == kUcsiOpRead && length != 64 && length != QCOM_UCSI_MAX_MESSAGE) return;
            if (opcode == kUcsiOpWrite && length != 16) return;
            ucsiTimer->cancelTimeout();
            ucsiPending = 0;
            if (ucsi_get32(data + length - 4)) {
                ucsi.state = kUcsiFailed;
                ucsi.status_valid = 0;
                reportUcsi();
                return;
            }
        }
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        const uint32_t changes = ucsi.changes;
        const bool firstStatus = !ucsi.status_valid;
        const uint32_t n = ucsi_receive(&ucsi, data, length, out);
        sendUcsi(out, n);
        if (ucsi.status_valid && tb710fu_otg_ucsi_update) {
            tb710fu_otg_ucsi_update(ucsi.connected, ucsi.usb, ucsi.partner, ucsi.status);
        }
        if (ucsi.changes != changes || (firstStatus && ucsi.status_valid)) {
            tb710fu_battmgr_refresh(&bm, 0);
            pump();
        }
    }
    static void ucsiAction(OSObject *owner, IOTimerEventSource *) {
        Tb710fuBattery *self = OSDynamicCast(Tb710fuBattery, owner);
        if (!self || !self->wasUp) return;
        if (self->ucsiPending) {
            self->ucsiPending = 0;
            self->ucsi.state = kUcsiFailed;
            self->ucsi.status_valid = 0;
        }
        uint8_t out[QCOM_UCSI_MAX_MESSAGE];
        const uint32_t n = self->ucsi.state == kUcsiFailed ? 0 : ucsi_tick(&self->ucsi, out);
        if (self->ucsi.state == kUcsiFailed) self->ucsi.status_valid = 0;
        self->sendUcsi(out, n);
    }
    void number(const char *key, int64_t value) {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        OSNumber *n = OSNumber::withNumber((unsigned long long)value, 32);
        if (symbol && n) setPSProperty(symbol, n);
        OSSafeReleaseNULL(n); OSSafeReleaseNULL(symbol);
    }
    // The snapshot uses -1 for a field the firmware did not report.
    void known(const char *key, int value) {
        if (value >= 0) setProperty(key, static_cast<uint32_t>(value), 32);
        else removeProperty(key);
    }
    void flag(const char *key, bool value) {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        if (symbol) setPSProperty(symbol, value ? kOSBooleanTrue : kOSBooleanFalse);
        OSSafeReleaseNULL(symbol);
    }
    void string(const char *key, const char *value) {
        const OSSymbol *symbol = OSSymbol::withCString(key);
        OSString *str = OSString::withCString(value);
        if (symbol && str) setPSProperty(symbol, str);
        OSSafeReleaseNULL(str); OSSafeReleaseNULL(symbol);
    }
    void recordRaw() {
        static const int fields[7] = {BmCapacity, BmGauge1Remaining, BmGauge1Full, BmGauge2Remaining, BmGauge2Full, BmTemperature, BmCurrent};
        for (unsigned i = 0; i < 7; ++i) native_battery_raw[i] = (bm.valid >> fields[i]) & 1 ? bm.value[fields[i]] : -999999;
        native_battery_raw[7] = (int32_t)bm.valid;
        native_battery_raw[8] = bm.last_timeout;
        native_battery_raw[9] = (bm.valid >> BmCtrlLimit) & 1 ? bm.value[BmCtrlLimit] : -1;
    }
    // Creating and releasing only queue an event for the root domain's own work loop.
    void updateAwake() {
        const uint64_t now = uptimeNs();
        if (tb710fu_adsp_has_fatal && tb710fu_adsp_has_fatal()) awake.linkLost();
        const bool hold = awake.decide(__atomic_load_n(&gAwakeMode, __ATOMIC_ACQUIRE) != 0, now);
        IOPMrootDomain *root = IOService::getPMRootDomain();
        if (root && hold && awakeAssertion == kIOPMUndefinedDriverAssertionID) {
            awakeAssertion = root->createPMAssertion(kIOPMDriverAssertionCPUBit, kIOPMDriverAssertionLevelOn,
                                                     this, "TB710FU charging");
            if (awakeAssertion != kIOPMUndefinedDriverAssertionID) {
                awakeSinceNs = now;
                printf("TB710FU battery: charge-awake held\n");
            }
        } else if (root && !hold && awakeAssertion != kIOPMUndefinedDriverAssertionID) {
            root->releasePMAssertion(awakeAssertion);
            awakeAssertion = kIOPMUndefinedDriverAssertionID;
            awakeTotalNs += now - awakeSinceNs;
            printf("TB710FU battery: charge-awake released (%s)\n", Tb710fuChargeAwake::name(awake.reason));
        }
        if (const uint64_t left = awake.graceLeftNs(now)) awakeTimer->setTimeoutMS((uint32_t)(left / 1000000u) + 1u);
        else awakeTimer->cancelTimeout();

        const bool held = awakeAssertion != kIOPMUndefinedDriverAssertionID;
        __atomic_store_n(&gAwakeHeldS, (uint32_t)((awakeTotalNs + (held ? now - awakeSinceNs : 0)) / 1000000000u), __ATOMIC_RELAXED);
        __atomic_store_n(&gAwakeHolds, awake.holds, __ATOMIC_RELAXED);
        __atomic_store_n(&gAwakeReason, awake.reason, __ATOMIC_RELAXED);
        __atomic_store_n(&gAwakeHeld, held ? 1u : 0u, __ATOMIC_RELEASE);
    }
    static void awakeAction(OSObject *owner, IOTimerEventSource *) {
        if (Tb710fuBattery *self = OSDynamicCast(Tb710fuBattery, owner)) self->updateAwake();
    }
    static void dipAction(OSObject *owner, IOTimerEventSource *) {
        Tb710fuBattery *self = OSDynamicCast(Tb710fuBattery, owner);
        if (self && self->wasUp) self->publish();
    }
    // The link died while a loss was hidden: nothing will confirm it any more, so report it now.
    void endDip() {
        dipTimer->cancelTimeout();
        if (!dip.losing) return;
        if (published) {
            setExternalConnected(false);
            setExternalChargeCapable(false);
            setIsCharging(false);
            flag("AppleRawExternalConnected", false);
            setAdapterInfo(0);
            setTimeRemaining(0xffff);
            tb710fu_smc_update(batteryInstalled(), false, (int)voltage());
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
            if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
                root->receivePowerNotification(1u << 18);  // kIOPMSetACAdaptorConnected, as in publish()
                rootAcSent = 0;
            }
#endif
            lastNotified.valid = false;
            updateStatus();
        }
        dip = {};
    }
    void publish() {
        Tb710fuBatterySnapshot s = {};
        tb710fu_battmgr_snapshot(&bm, &s);
        tb710fu_battmgr_keep_charge(&keeper, &s, uptimeS());
        const uint64_t sampleMach = mach_absolute_time();
        if (s.temperature_valid) {
            const int32_t rounded = (s.temperature >= 0) ? (s.temperature + 5) / 10 : (s.temperature - 5) / 10;
            __atomic_store_n(&gBatteryTempDeciC, rounded, __ATOMIC_RELAXED);
            __atomic_store_n(&gBatteryTempMach, sampleMach, __ATOMIC_RELEASE);
        } else {
            __atomic_store_n(&gBatteryTempMach, 0ull, __ATOMIC_RELEASE);
            __atomic_store_n(&gBatteryTempDeciC, -1, __ATOMIC_RELAXED);
        }
        const int adapterMa = s.usb_max_ua > 0 ? s.usb_max_ua / 1000 : s.adapter_ma;
        const int adapterWatts = s.external
            ? (int)(((int64_t)s.adapter_mv * adapterMa + 500000) / 1000000)
            : 0;
        const Tb710fuChargeAwake::Input source = {
            .external = s.external != 0, .sourceKnown = s.adapter_mv > 0 && s.usb_max_ua > 0,
            .full = s.fully_charged != 0, .critical = s.critical && s.charge_known, .chargeKnown = s.charge_known != 0,
            .tempValid = s.temperature_valid != 0,
            .charging = s.charging || (s.battery_power_valid && s.current_ma > 0), .type = s.adapter_type, .watts = adapterWatts,
            .percent = s.percent, .tempDeciC = (s.temperature + (s.temperature >= 0 ? 5 : -5)) / 10,
        };
        awake.observe(source, uptimeNs());
        updateAwake();
        if (IOSimpleLock *lock = __atomic_load_n(&gPowerSampleLock, __ATOMIC_ACQUIRE)) {
            const PowerSample sample = {s, bm.valid, bm.cycles_done, sampleMach};
            const uint64_t wall = wallS();
            IOSimpleLockLock(lock);
            gPowerSample = sample;
            recordPdTraceLocked(s, ucsi.status_valid ? ucsi.status : 0u, ucsi.status_valid ? ucsi.rdo : 0u, wall);
            IOSimpleLockUnlock(lock);
        }
        // Everything above keeps the raw reading; macOS keeps the previous one during a short loss.
        const uint64_t dipNow = uptimeNs();
        const bool hidden = dip.hide(s.external_known != 0, s.external != 0, dipNow);
        if (hidden) dipTimer->setTimeoutMS((uint32_t)(dip.leftNs(dipNow) / 1000000u) + 1u);
        else dipTimer->cancelTimeout();
        if (hidden && published) return;
        setBatteryInstalled(s.present);
        if (s.external_known) {
            setExternalConnected(s.external);
            setExternalChargeCapable(s.external);
            flag("AppleRawExternalConnected", s.external);
        }
        if (s.external_known && s.status_known) setIsCharging(s.charging);
        const bool atWarn = s.present && s.external_known && !s.external && s.charge_known &&
            s.percent <= TB710FU_WARN_PERCENT;
        setAtWarnLevel(atWarn);
        setAtCriticalLevel(s.critical);
        if (s.charge_known) setCurrentCapacity((unsigned)s.percent);
        setMaxCapacity(100);
        setVoltage((unsigned)(s.voltage_mv > 0 ? s.voltage_mv : 0));
        setAmperage(s.current_ma);
        if (s.cycles > 0) setCycleCount((unsigned)s.cycles);
        setTimeRemaining(s.charging ? (s.time_to_full_min >= 0 ? s.time_to_full_min : 0xffff)
                                    : (s.time_to_empty_min >= 0 ? s.time_to_empty_min : 0xffff));
        setAdapterInfo(s.external ? (adapterWatts > 0 ? adapterWatts : 1) : 0);
        if (!serialPublished) {
            if (const OSSymbol *ser = OSSymbol::withCString("TB710FU-BAT-0001")) {
                setSerial(const_cast<OSSymbol *>(ser));
                ser->release();
                serialPublished = true;
            }
        }
        int maxCapPct = 0;
        if (s.full_mah > 0 && s.design_mah > 0) {
            maxCapPct = (int)(((int64_t)s.full_mah * 100 + s.design_mah / 2) / s.design_mah);
            if (maxCapPct < 1) maxCapPct = 1;
            if (maxCapPct > 100) maxCapPct = 100;
        }
        string(kIOPMPSBatteryHealthKey, (maxCapPct > 0 && maxCapPct < 80) ? "Check Battery" : "Good");
        number("PermanentFailureStatus", 0);
        if (maxCapPct > 0) number("MaximumCapacityPercent", maxCapPct);
        if (s.external_known && s.status_known) flag("FullyCharged", s.fully_charged);
        number("InstantAmperage", s.current_ma);
        setProperty("Tb710fuPowerCycle", bm.cycles_done, 32);
        setProperty("Tb710fuChargeState", static_cast<uint64_t>(s.charge_state), 32);
        setProperty("Tb710fuBatteryPowerValid", s.battery_power_valid ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("Tb710fuUsbInputPowerValid", s.usb_power_valid ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("Tb710fuUsbInputVoltageMv", static_cast<uint32_t>(s.adapter_mv), 32);
        setProperty("Tb710fuUsbInputCurrentMa", static_cast<uint32_t>(s.adapter_ma), 32);
        known("Tb710fuUsbCurrentMaxUa", s.usb_max_ua);
        known("Tb710fuUsbInputLimitUa", s.usb_limit_ua);
        known("Tb710fuUsbSourceWatts", s.source_watts);
        known("Tb710fuUsbPdVerified", s.pd_verified);
        known("Tb710fuUsbInputSuspended", s.input_suspended);
        if (s.temperature_valid) number("Temperature", s.temperature);
        if (s.raw_mah > 0) number("AppleRawCurrentCapacity", s.raw_mah);
        if (s.full_mah > 0) {number("AppleRawMaxCapacity", s.full_mah); number("NominalChargeCapacity", s.full_mah);}
        if (s.design_mah > 0) number("DesignCapacity", s.design_mah);
        if (s.ctrl_limit_ua > 0) number("ChargeControlLimit", s.ctrl_limit_ua / 1000);
        if (OSDictionary *bdata = OSDictionary::withCapacity(6)) {
            const auto putNum = [&](const char *k, int64_t v) {
                OSNumber *n = OSNumber::withNumber((unsigned long long)v, 32);
                if (n) { bdata->setObject(k, n); n->release(); }
            };
            if (s.design_mah > 0) putNum("DesignCapacity", s.design_mah);
            if (s.full_mah > 0) { putNum("NominalChargeCapacity", s.full_mah); putNum("FullChargeCapacity", s.full_mah); }
            putNum("CycleCount", s.cycles > 0 ? s.cycles : 0);
            putNum("PermanentFailureStatus", 0);
            if (s.charge_known) putNum("StateOfCharge", s.percent);
            const OSSymbol *key = OSSymbol::withCString("BatteryData");
            if (key) setPSProperty(key, bdata);
            OSSafeReleaseNULL(key);
            bdata->release();
        }
        if (OSDictionary *cdata = OSDictionary::withCapacity(3)) {
            const auto putNum = [&](const char *k, uint32_t v) {
                OSNumber *n = OSNumber::withNumber((unsigned long long)v, 32);
                if (n) { cdata->setObject(k, n); n->release(); }
            };
            putNum("IsCharging", s.charging ? 1u : 0u);
            putNum("NotChargingReason", (!s.external || s.charging) ? 0u : 0x1u);
            putNum("SlowChargingReason", 0u);
            const OSSymbol *key = OSSymbol::withCString("ChargerData");
            if (key) setPSProperty(key, cdata);
            OSSafeReleaseNULL(key);
            cdata->release();
        }
        OSDictionary *adapter = OSDictionary::withCapacity(5);
        if (adapter) {
            // The same family mapping sheng verified: the USB family's error space, 0xe0004000 + n.
            uint32_t family = 0xe0004007u;  // unknown
            switch (s.adapter_type) {
            case 1: family = 0xe0004000u; break;  // SDP, a host port
            case 2: family = 0xe0004004u; break;  // DCP
            case 3: family = 0xe0004005u; break;  // CDP
            case 5: family = 0xe0004009u; break;  // Type-C
            case 6: case 7: case 8: family = 0xe000400au; break;  // PD, PD DRP, PD PPS
            default: break;
            }
            OSNumber *fam = OSNumber::withNumber((unsigned long long)family, 32);
            if (fam) {adapter->setObject(kIOPMPSAdapterDetailsFamilyKey, fam); fam->release();}
            if (s.external) {
                OSNumber *w  = OSNumber::withNumber((unsigned long long)(adapterWatts > 0 ? adapterWatts : 1), 32);
                OSNumber *mv = OSNumber::withNumber((unsigned long long)s.adapter_mv, 32);
                OSNumber *ma = OSNumber::withNumber((unsigned long long)adapterMa, 32);
                if (w)  {adapter->setObject(kIOPMPSAdapterDetailsWattsKey, w); w->release();}
                if (mv) {adapter->setObject(kIOPMPSAdapterDetailsVoltage, mv); mv->release();}
                if (ma) {adapter->setObject(kIOPMPSAdapterDetailsAmperageKey, ma); ma->release();}
            }
            const OSSymbol *key = OSSymbol::withCString(kIOPMPSAdapterDetailsKey);
            if (key) {
                if (s.external) setPSProperty(key, adapter);
                else removeProperty(key);
            }
            OSSafeReleaseNULL(key);
            adapter->release();
        }
        native_battery_stats[1] = s.percent; native_battery_stats[2] = s.voltage_mv; native_battery_stats[3] = s.current_ma;
        native_battery_stats[4] = s.temperature;
        native_battery_stats[5] = s.present | s.external << 1 | s.charging << 2 | s.fully_charged << 3 | bm.enabled << 4;
        native_battery_stats[10] = (bm.valid >> BmUsbType) & 1 ? bm.value[BmUsbType] : -1;
        native_battery_stats[11] = s.full_mah; native_battery_stats[12] = s.design_mah; native_battery_stats[13] = s.cycles;
        recordRaw();
        tb710fu_smc_update(s.present, s.external_known && s.external, s.voltage_mv);
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
        if (s.external_known) {
            const int extVal = s.external ? 1 : 0;
            if (rootAcSent != extVal) {
                if (IOPMrootDomain *root = IOService::getPMRootDomain()) {
                    // IOPMPrivate.h: kIOPMSetValue = (1<<16), kIOPMSetACAdaptorConnected = (1<<18)
                    constexpr UInt32 kAcNotify = (1u << 18);
                    constexpr UInt32 kSetVal   = (1u << 16);
                    root->receivePowerNotification(extVal ? (kAcNotify | kSetVal) : kAcNotify);
                    rootAcSent = extVal;
                }
            }
        }
#endif
        if (!published && !s.charge_known) return;  // no charge reading yet: 0 % would read as an empty battery
        if (!published) {
            // The properties are in place before anyone finds the service.
            published = true;
            registerService();
            native_battery_stats[0] = 4;
            printf("TB710FU battery: published %d%% %d mV %d mA charging=%d\n",
                   s.percent, s.voltage_mv, s.current_ma, s.charging);
        }
        uint64_t nowNs = 0;
        absolutetime_to_nanoseconds(mach_absolute_time(), &nowNs);
        const bool changed = !lastNotified.valid ||
            lastNotified.present != s.present ||
            lastNotified.external != s.external ||
            lastNotified.charging != s.charging ||
            lastNotified.fully_charged != s.fully_charged ||
            lastNotified.warn != (atWarn ? 1 : 0) ||
            lastNotified.critical != s.critical ||
            lastNotified.percent != s.percent ||
            lastNotified.adapter_type != s.adapter_type ||
            (nowNs - lastNotified.time_ns) >= 60000000000ULL;
        if (changed) {
            lastNotified = {true, s.present, s.external, s.charging, s.fully_charged,
                            atWarn ? 1 : 0, s.critical, s.percent, s.adapter_type, nowNs};
            updateStatus();
        }
    }
    void counters() {
        native_battery_stats[6] = (int32_t)bm.cycles_done;
        native_battery_stats[7] = (int32_t)bm.responses;
        native_battery_stats[8] = (int32_t)(bm.timeouts | bm.errors << 16);
        native_battery_stats[9] = (int32_t)bm.notifications;
        native_battery_stats[14] = (native_battery_stats[14] & 0xffff) | (int32_t)(bm.ignored << 16);
    }
    void handle(int result) {
        if (result == BmCycleDone) publish();
        else updateAwake();
        pump();
        counters();
    }

    static void inboxAction(OSObject *owner, IOInterruptEventSource *, int) {
        Tb710fuBattery *self = OSDynamicCast(Tb710fuBattery, owner);
        if (!self || !self->link) return;
        if (__atomic_exchange_n(&self->channelChanged, 0u, __ATOMIC_ACQ_REL)) {
            const bool up = __atomic_load_n(&self->channelUp, __ATOMIC_ACQUIRE) != 0;
            // A down/up pair may coalesce into one event. Remember the loss so the readings are re-read.
            if (__atomic_exchange_n(&self->channelLost, 0u, __ATOMIC_ACQ_REL)) {
                self->request->cancelTimeout();
                self->ucsiTimer->cancelTimeout();
                self->ucsiPending = 0;
                self->ucsi = {};
                self->reportUcsi();
                tb710fu_battmgr_init(&self->bm);
                self->bm.sdp_limit_ua = self->sdpLimit;
                __atomic_store_n(&gBatteryTempMach, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&gBatteryTempDeciC, -1, __ATOMIC_RELAXED);
                self->awake.linkLost();
                self->endDip();
                self->wasUp = false;
            }
            const bool before = self->wasUp;
            self->wasUp = up;
            if (up && !before) {
                native_battery_stats[0] = self->published ? 4 : 3;
                uint8_t enable[TB710FU_BATTMGR_ENABLE_BYTES];
                tb710fu_power_link_send(self->link, enable, tb710fu_battmgr_enable_request(enable));
                tb710fu_battmgr_refresh(&self->bm, 1);
                self->pump();
                if (self->ucsiEnabled) {
                    uint8_t out[QCOM_UCSI_MAX_MESSAGE];
                    const uint32_t n = ucsi_start(&self->ucsi, out);
                    self->sendUcsi(out, n);
                    uint8_t amReq[QCOM_ALTMODE_REQ_BYTES];
                    memset(&self->altmode, 0, sizeof(self->altmode));
                    (void)tb710fu_power_link_send(self->link, amReq, altmode_enable_request(amReq));
                }
                self->refresh->setTimeoutMS(kRefreshMs);
                printf("TB710FU battery: channel up\n");
            }
            if (!up && before) {
                self->request->cancelTimeout();
                tb710fu_battmgr_init(&self->bm);
                self->bm.sdp_limit_ua = self->sdpLimit;
                __atomic_store_n(&gBatteryTempMach, 0ull, __ATOMIC_RELEASE);
                __atomic_store_n(&gBatteryTempDeciC, -1, __ATOMIC_RELAXED);
                self->awake.linkLost();
                self->endDip();
                printf("TB710FU battery: channel down\n");
            }
        }
        self->updateAwake();
        for (;;) {
            uint8_t data[kMessage];
            uint32_t length = 0;
            IOSimpleLockLock(self->ringLock);
            if (self->ringCount) {
                auto &slot = self->ring[self->ringHead];
                length = slot.length;
                memcpy(data, slot.data, length);
                self->ringHead = (self->ringHead + 1) % kRing;
                self->ringCount--;
            }
            IOSimpleLockUnlock(self->ringLock);
            if (!length) break;
            if (length >= 12 && ucsi_get32(data) == QCOM_UCSI_OWNER) {
                self->receiveUcsi(data, length);
                continue;
            }
            if (length >= 12 && altmode_get32(data) == QCOM_ALTMODE_OWNER) {
                uint8_t amAck[QCOM_ALTMODE_REQ_BYTES];
                int changed = 0;
                const uint32_t n = altmode_receive(&self->altmode, data, length, amAck, &changed);
                if (n && self->wasUp && self->link) {
                    (void)tb710fu_power_link_send(self->link, amAck, n);
                }
                if (changed) {
                    printf("TB710FU AltMode: port=%u orient=%u mux=%u svid=0x%04x pin=%u hpd=%u irq=%u (cnt=%u)\n",
                           self->altmode.port, self->altmode.orientation, self->altmode.mux_ctrl,
                           self->altmode.svid, self->altmode.pin_assignment,
                           self->altmode.hpd_state, self->altmode.hpd_irq, self->altmode.notifies);
                    if (tb710fu_dp_altmode_update) {
                        tb710fu_dp_altmode_update(self->altmode.port, self->altmode.orientation,
                                                  self->altmode.mux_ctrl, self->altmode.svid,
                                                  self->altmode.pin_assignment,
                                                  self->altmode.hpd_state, self->altmode.hpd_irq);
                    }
                }
                continue;
            }
            const int result = tb710fu_battmgr_receive(&self->bm, data, length);
            if (result == BmAnswer || result == BmCycleDone) self->request->cancelTimeout();
            self->handle(result);
        }
    }
    static void requestAction(OSObject *owner, IOTimerEventSource *) {
        Tb710fuBattery *self = OSDynamicCast(Tb710fuBattery, owner);
        if (!self || !self->wasUp) return;
        const uint32_t before = self->bm.cycles_done;
        tb710fu_battmgr_timeout(&self->bm);
        self->handle(self->bm.cycles_done != before ? BmCycleDone : BmAnswer);
    }
    static void refreshAction(OSObject *owner, IOTimerEventSource *sender) {
        Tb710fuBattery *self = OSDynamicCast(Tb710fuBattery, owner);
        if (!self || !self->wasUp) return;
        tb710fu_battmgr_refresh(&self->bm, ++self->refreshes % kSlowEvery == 0);
        self->handle(BmAnswer);
        sender->setTimeoutMS(kRefreshMs);
    }

public:
    bool startBattery() {
        tb710fu_battmgr_init(&bm);
        uint32_t ma = 0;
        if (PE_parse_boot_argn("usb-sdp-ma", &ma, sizeof ma)) bm.sdp_limit_ua = ma > 3000 ? 3000000u : ma * 1000u;
        sdpLimit = bm.sdp_limit_ua;
        uint32_t enableUcsi = 1;
        PE_parse_boot_argn("tb710fu-ucsi", &enableUcsi, sizeof enableUcsi);
        ucsiEnabled = enableUcsi != 0;
        loop = IOWorkLoop::workLoop();
        ringLock = IOSimpleLockAlloc();
        inbox = IOInterruptEventSource::interruptEventSource(this, &Tb710fuBattery::inboxAction);
        request = IOTimerEventSource::timerEventSource(this, &Tb710fuBattery::requestAction);
        refresh = IOTimerEventSource::timerEventSource(this, &Tb710fuBattery::refreshAction);
        ucsiTimer = IOTimerEventSource::timerEventSource(this, &Tb710fuBattery::ucsiAction);
        awakeTimer = IOTimerEventSource::timerEventSource(this, &Tb710fuBattery::awakeAction);
        dipTimer = IOTimerEventSource::timerEventSource(this, &Tb710fuBattery::dipAction);
        if (!loop || !ringLock || !inbox || !request || !refresh || !ucsiTimer || !awakeTimer || !dipTimer ||
            loop->addEventSource(dipTimer) != kIOReturnSuccess ||
            loop->addEventSource(awakeTimer) != kIOReturnSuccess ||
            loop->addEventSource(inbox) != kIOReturnSuccess || loop->addEventSource(request) != kIOReturnSuccess ||
            loop->addEventSource(refresh) != kIOReturnSuccess || loop->addEventSource(ucsiTimer) != kIOReturnSuccess)
            return false;
        native_battery_stats[0] = 1;
        if (!tb710fu_power_link_acquire || !tb710fu_power_link_send) {
            printf("TB710FU battery: no PMIC GLINK transport in this kernel; ADSP battery channel unread\n");
            native_battery_stats[0] = -1;
            return false;
        }
        const Tb710fuPowerLinkClient client = {&Tb710fuBattery::linkState, &Tb710fuBattery::linkReceive};
        link = tb710fu_power_link_acquire(kChannel, kMessage, 4, &client, this);
        if (!link) {
            printf("TB710FU battery: the ADSP transport is not running (add adsp=2); channel %s unread\n", kChannel);
            native_battery_stats[0] = -2;
            return false;
        }
        native_battery_stats[0] = 2;
        inbox->interruptOccurred(nullptr, nullptr, 0);
        return true;
    }
    void awakeModeChanged() { inbox->interruptOccurred(nullptr, nullptr, 0); }
};
OSDefineMetaClassAndStructors(Tb710fuBattery, IOPMPowerSource)

// Called by Macos27Services.cpp before postModLoad (the constructor below is deferred, like the AES class).
extern "C" void tb710fu_battery_meta_init(void) __asm__("__GLOBAL__sub_I_Tb710fuBattery.cpp");

namespace {
Tb710fuBattery *gAwakeBattery;
struct sysctl_oid gAwakeOid, gAwakeStatusOid;

int awakeControl(struct sysctl_oid *oid, void *, int, struct sysctl_req *req)
{
    int mode = __atomic_load_n(&gAwakeMode, __ATOMIC_ACQUIRE);
    const int error = sysctl_handle_int(oid, &mode, 0, req);
    if (error || !req->newptr) return error;
    if (mode < 0 || mode > 1) return EINVAL;
    __atomic_store_n(&gAwakeMode, mode, __ATOMIC_RELEASE);
    gAwakeBattery->awakeModeChanged();
    return 0;
}

int awakeStatus(struct sysctl_oid *, void *, int, struct sysctl_req *req)
{
    char text[128];
    const int length = snprintf(text, sizeof(text), "mode=%d held=%u reason=%s holds=%u held_s=%u",
        __atomic_load_n(&gAwakeMode, __ATOMIC_ACQUIRE), __atomic_load_n(&gAwakeHeld, __ATOMIC_ACQUIRE),
        Tb710fuChargeAwake::name(__atomic_load_n(&gAwakeReason, __ATOMIC_RELAXED)),
        __atomic_load_n(&gAwakeHolds, __ATOMIC_RELAXED), __atomic_load_n(&gAwakeHeldS, __ATOMIC_RELAXED));
    if (length < 0) return EIO;
    return SYSCTL_OUT(req, text, (size_t)length + 1);
}

void registerAwakeControl(Tb710fuBattery *battery)
{
    gAwakeBattery = battery;
    gAwakeOid.oid_parent = gAwakeStatusOid.oid_parent = &sysctl__kern_children;
    gAwakeOid.oid_number = gAwakeStatusOid.oid_number = OID_AUTO;
    gAwakeOid.oid_kind = int(CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gAwakeOid.oid_name = "tb710fu_charge_awake";
    gAwakeOid.oid_handler = awakeControl;
    gAwakeOid.oid_fmt = "I";
    gAwakeOid.oid_descr = "TB710FU stay in dark wake while a charger fills the battery (0=off 1=on)";
    gAwakeOid.oid_version = SYSCTL_OID_VERSION;
    gAwakeStatusOid.oid_kind = int(CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED | CTLFLAG_OID2);
    gAwakeStatusOid.oid_name = "tb710fu_charge_awake_status";
    gAwakeStatusOid.oid_handler = awakeStatus;
    gAwakeStatusOid.oid_fmt = "A";
    gAwakeStatusOid.oid_descr = "TB710FU charge_awake: held or not, reason, times and seconds held";
    gAwakeStatusOid.oid_version = SYSCTL_OID_VERSION;
    sysctl_register_oid(&gAwakeOid);
    sysctl_register_oid(&gAwakeStatusOid);
}
} // namespace

extern "C" int tb710fu_battery_temp_deci_c(void)
{
    const uint64_t ts = __atomic_load_n(&gBatteryTempMach, __ATOMIC_ACQUIRE);
    if (!ts) return -1;
    const uint64_t now = mach_absolute_time();
    if (now < ts) return -1;
    uint64_t ageNs = 0;
    absolutetime_to_nanoseconds(now - ts, &ageNs);
    if (ageNs > 180000000000ULL) return -1;
    return static_cast<int>(__atomic_load_n(&gBatteryTempDeciC, __ATOMIC_RELAXED));
}

// Whether the charging assertion keeps the system out of sleep (kern.tb710fu_charge_awake).
extern "C" int tb710fu_charge_awake_held(void)
{
    return __atomic_load_n(&gAwakeHeld, __ATOMIC_ACQUIRE) != 0u;
}

// 1 external power, 0 none, -1 unknown or older than one missed refresh.
extern "C" int tb710fu_battery_external(void)
{
    IOSimpleLock *lock = __atomic_load_n(&gPowerSampleLock, __ATOMIC_ACQUIRE);
    if (!lock) return -1;
    IOSimpleLockLock(lock);
    const uint64_t time = gPowerSample.time;
    const bool known = hasSampleFields(gPowerSample.valid, 1u << BmUsbOnline);
    const int external = gPowerSample.readings.external ? 1 : 0;
    IOSimpleLockUnlock(lock);
    if (!time || !known) return -1;
    uint64_t ageNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - time, &ageNs);
    return ageNs > 90000000000ULL ? -1 : external;
}

// From the standby driver's power notification, thread context.
extern "C" void tb710fu_battery_power_mark(int wake, const char *reason)
{
    IOSimpleLock *lock = __atomic_load_n(&gPowerSampleLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    PdTraceEntry e = {};
    e.wall_s = wallS();
    e.uptime_s = uptimeS();
    if (wake) snprintf(e.mark, sizeof(e.mark), "wake:%s", reason);
    else strlcpy(e.mark, reason, sizeof(e.mark));
    IOSimpleLockLock(lock);
    appendPdTraceLocked(e);
    IOSimpleLockUnlock(lock);
}

extern "C" void tb710fu_battery_report(void)
{
    IOSimpleLock *lock = __atomic_load_n(&gPowerSampleLock, __ATOMIC_ACQUIRE);
    if (!lock || !IOSimpleLockTryLock(lock)) {
        printf("TB710FU power: PMIC GLINK sample unavailable\n");
        return;
    }
    const PowerSample sample = gPowerSample;
    IOSimpleLockUnlock(lock);
    if (!sample.time) {
        printf("TB710FU power: waiting for first PMIC GLINK refresh\n");
        return;
    }

    uint64_t ageNs = 0;
    absolutetime_to_nanoseconds(mach_absolute_time() - sample.time, &ageNs);
    const Tb710fuBatterySnapshot &s = sample.readings;
    printf("TB710FU power: source=pmic-glink cycle=%u age_ms=%llu external=%d charging=%d\n",
           sample.cycle, (unsigned long long)(ageNs / 1000000),
           hasSampleFields(sample.valid, 1u << BmUsbOnline) ? s.external : -1,
           hasSampleFields(sample.valid, (1u << BmUsbOnline) | (1u << BmStatus)) ? s.charging : -1);
    printf("TB710FU power: adapter_type=%d source_w=%d usb_max_ua=%d usb_limit_ua=%d pd_verified=%d input_suspended=%d\n",
           s.adapter_type, s.source_watts, s.usb_max_ua, s.usb_limit_ua, s.pd_verified, s.input_suspended);
    if (s.battery_power_valid) {
        printf("TB710FU power: battery_mv=%d battery_ma=%d battery_mw=%lld (negative=discharge)\n",
               s.voltage_mv, s.current_ma, (long long)s.voltage_mv * s.current_ma / 1000);
    } else {
        printf("TB710FU power: battery sample unavailable\n");
    }
    if (s.usb_power_valid) {
        printf("TB710FU power: usb_mv=%d usb_ma=%d usb_mw=%lld\n",
               s.adapter_mv, s.adapter_ma, (long long)s.adapter_mv * s.adapter_ma / 1000);
    } else {
        printf("TB710FU power: USB input sample unavailable (mv=%d ma=%d)\n", s.adapter_mv, s.adapter_ma);
    }
    printf("TB710FU batt-raw: pct=%d cap=%d full=%d des=%d valid=%08x\n",
           s.percent, native_battery_raw[0], s.full_mah, s.design_mah, sample.valid);
    PdTraceEntry snap[16];
    const unsigned count = copyPdTrace(snap, 16u);
    for (unsigned i = 0u; i < count; ++i) {
        char line[256];
        if (formatPdTrace(snap[i], line, sizeof(line)) > 0) printf("TB710FU pd-trace[%u]: %s\n", i, line);
    }
}

extern "C" void tb710fu_battery_start(void)
{
    uint32_t enabled = 0;
    if (!PE_parse_boot_argn("battery", &enabled, sizeof enabled) || !enabled) {
        printf("TB710FU battery: not requested (add battery=1)\n");
        return;
    }
    __atomic_store_n(&gPowerSampleLock, IOSimpleLockAlloc(), __ATOMIC_RELEASE);
    tb710fu_smc_publish();
    survey();
    Tb710fuBattery *battery = OSTypeAlloc(Tb710fuBattery);
    if (!battery || !battery->init() || !battery->attach(IOService::getPlatform())) {
        if (battery) battery->release();
        native_battery_stats[0] = -1;
        printf("TB710FU battery: service did not attach\n");
        return;
    }
    if (!battery->startBattery()) {
        native_battery_stats[0] = native_battery_stats[0] > 0 ? -native_battery_stats[0] - 1 : -1;
        battery->detach(IOService::getPlatform());
        battery->release();
        return;
    }
    registerChargeTrace();
    registerAwakeControl(battery);
    battery->release();  // the platform's attachment keeps it
}
