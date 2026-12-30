/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host test for the TB710FU battery manager codec: a fake DSP answers the requests the codec makes, the codec's
 * snapshot is compared with the values that were answered. No hardware, no IOKit. Build and run:
 *   python3 scripts/check-tb710fu-power-host.py
 */
#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "../package/Tb710fuPower/Tb710fuBattmgr.h"

static int failures;

#define CHECK(cond) do { if (!(cond)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); ++failures; } } while (0)

typedef struct {
    uint32_t opcode, property, value, result;
} Answer;

static const Answer kAnswers[] = {
    {TB710FU_BATTMGR_OP_BATTERY_GET, 0, 1, 0},          /* status: charging */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 2, 1, 0},          /* present */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 4, 7240, 0},       /* capacity 72.40 % */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 7, 4265000, 0},    /* voltage 4265 mV */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 9, (uint32_t)-1500000, 0},  /* current: discharge positive, -1500 mA means charging */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 12, 2050, 0},      /* temperature 20.50 C */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 14, 7100000, 0},   /* charge counter 7100 mAh */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 20, 0, 0},         /* time to empty: none */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 19, 3600, 0},      /* time to full 60 min */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 17, 9800000, 0},   /* full 9800 mAh */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 16, 9900000, 0},   /* design 9900 mAh */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 15, 172, 0},       /* cycles */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 3, 1, 0},          /* charge type */
    {TB710FU_BATTMGR_OP_BATTERY_GET, 10, 3000000, 0},   /* charge control limit 3000 mA */
    {TB710FU_BATTMGR_OP_USB_GET, 0, 1, 0},              /* USB online */
    {TB710FU_BATTMGR_OP_USB_GET, 6, 6, 0},              /* USB type: PD */
    {TB710FU_BATTMGR_OP_USB_GET, 1, 9000000, 0},        /* 9 V */
    {TB710FU_BATTMGR_OP_USB_GET, 3, 2000000, 0},        /* 2 A */
    {TB710FU_BATTMGR_OP_USB_GET, 7, 6, 0},              /* adapter type */
    {TB710FU_BATTMGR_OP_USB_GET, 5, 2000000, 0},        /* input current limit */
    {TB710FU_BATTMGR_OP_USB_GET, 4, 3000000, 0},        /* port's most */
};

static void frame(uint8_t out[24], uint32_t opcode, uint32_t property, uint32_t value, uint32_t result)
{
    memset(out, 0, 24);
    out[0] = (uint8_t)TB710FU_BATTMGR_OWNER; out[1] = (uint8_t)(TB710FU_BATTMGR_OWNER >> 8);
    out[4] = (uint8_t)TB710FU_BATTMGR_TYPE_REQUEST;
    out[8] = (uint8_t)opcode;
    out[12] = (uint8_t)property;
    out[16] = (uint8_t)value; out[17] = (uint8_t)(value >> 8); out[18] = (uint8_t)(value >> 16); out[19] = (uint8_t)(value >> 24);
    out[20] = (uint8_t)result; out[21] = (uint8_t)(result >> 8); out[22] = (uint8_t)(result >> 16); out[23] = (uint8_t)(result >> 24);
}

static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }

/* Answers one request; returns the codec's result, or -1 when no request was due. */
static int answer(Tb710fuBattmgr *bm, int dropCapacity)
{
    uint8_t out[TB710FU_BATTMGR_REQUEST_BYTES];
    const uint32_t n = tb710fu_battmgr_next(bm, out);
    if (!n) return -1;
    CHECK(n == TB710FU_BATTMGR_REQUEST_BYTES);
    CHECK(get32(out) == TB710FU_BATTMGR_OWNER);
    CHECK(get32(out + 4) == TB710FU_BATTMGR_TYPE_REQUEST);
    const uint32_t opcode = get32(out + 8), property = get32(out + 16);
    if (opcode == TB710FU_BATTMGR_OP_USB_SET) {
        CHECK(property == 5);
        uint8_t reply[24];
        frame(reply, opcode, 5, 0, 0);
        return tb710fu_battmgr_receive(bm, reply, 24);
    }
    const Answer *found = NULL;
    for (unsigned i = 0; i < sizeof kAnswers / sizeof kAnswers[0]; ++i) {
        if (kAnswers[i].opcode == opcode && kAnswers[i].property == property) { found = &kAnswers[i]; break; }
    }
    CHECK(found != NULL);
    if (!found) return -1;
    uint8_t reply[24];
    const int capacity = opcode == TB710FU_BATTMGR_OP_BATTERY_GET && property == 4;
    frame(reply, opcode, property, found->value, capacity && dropCapacity ? 1 : found->result);
    return tb710fu_battmgr_receive(bm, reply, 24);
}

static void runCycle(Tb710fuBattmgr *bm, int dropCapacity)
{
    for (unsigned guard = 0; guard < 64; ++guard) {
        const int r = answer(bm, dropCapacity);
        if (r < 0) break;
        if (r == BmCycleDone) return;
    }
    CHECK(0 && "cycle did not finish");
}

static void test_full_cycle(void)
{
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    tb710fu_battmgr_refresh(&bm, 1);
    runCycle(&bm, 0);
    CHECK(bm.cycles_done == 1);
    CHECK(bm.responses == sizeof kAnswers / sizeof kAnswers[0]);

    Tb710fuBatterySnapshot s;
    memset(&s, 0, sizeof s);
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(s.present == 1);
    CHECK(s.external == 1);
    CHECK(s.charging == 1);
    CHECK(s.fully_charged == 0);
    CHECK(s.critical == 0);
    CHECK(s.percent == 72);
    CHECK(s.charge_known == 1);
    CHECK(s.voltage_mv == 4265);
    CHECK(s.current_ma == 1500);           /* the firmware's discharge-positive value negated */
    CHECK(s.temperature_valid == 1);
    CHECK(s.temperature == 2050);
    CHECK(s.raw_mah == 7100);
    CHECK(s.full_mah == 9800);
    CHECK(s.design_mah == 9900);
    CHECK(s.cycles == 172);
    CHECK(s.time_to_full_min == 60);
    CHECK(s.time_to_empty_min == -1);
    CHECK(s.adapter_type == 6);
    CHECK(s.adapter_mv == 9000);
    CHECK(s.adapter_ma == 2000);
    CHECK(s.usb_power_valid && s.battery_power_valid && s.source_watts == -1);
    CHECK(s.ctrl_limit_ua == 3000000);
}

static void test_unknown_capacity(void)
{
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    tb710fu_battmgr_refresh(&bm, 1);
    runCycle(&bm, 1);  /* BATT_CAPACITY failed; do not publish a spurious 0%. */
    Tb710fuBatterySnapshot s;
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(!s.charge_known);
}

/* One cycle in which the DSP answers only the fields in `answered`; the others time out, or fail when error is set.
 * The result is what the driver publishes at now_s. */
static Tb710fuBatterySnapshot chargeCycle(Tb710fuBattmgr *bm, Tb710fuChargeKeeper *k, uint64_t now_s, int percent,
                                          int online, int status, uint32_t answered, int error)
{
    uint8_t out[TB710FU_BATTMGR_REQUEST_BYTES], reply[24];
    const uint32_t before = bm->cycles_done;
    tb710fu_battmgr_refresh(bm, 0);
    while (bm->cycles_done == before) {
        if (!tb710fu_battmgr_next(bm, out)) { CHECK(0 && "cycle stopped"); break; }
        const unsigned field = bm->cursor;
        const uint32_t value = field == BmCapacity ? (uint32_t)(percent * 100) : field == BmUsbOnline ? (uint32_t)online :
                               field == BmStatus ? (uint32_t)status : field == BmPresent ? 1u : 0u;
        if (!((answered >> field) & 1u) && !error) { tb710fu_battmgr_timeout(bm); continue; }
        frame(reply, get32(out + 8), get32(out + 16), value, (answered >> field) & 1u ? 0 : 1);
        tb710fu_battmgr_receive(bm, reply, 24);
    }
    Tb710fuBatterySnapshot s;
    memset(&s, 0, sizeof s);
    tb710fu_battmgr_snapshot(bm, &s);
    tb710fu_battmgr_keep_charge(k, &s, now_s);
    return s;
}

enum { ALL = 0x7fffffff, NO_CHARGE = ALL & ~(1 << BmCapacity) };
static int warns(const Tb710fuBatterySnapshot *s)  /* publishCharge in Tb710fuBattery.cpp */
{
    return s->present && s->external_known && !s->external && s->charge_known && s->percent <= 10;
}

static void test_charge_kept(void)
{
    for (int error = 0; error < 2; ++error) {
        Tb710fuBattmgr bm;
        Tb710fuChargeKeeper k = {0};
        Tb710fuBatterySnapshot s;
        tb710fu_battmgr_init(&bm);
        /* Before the first reading: neither 0 % nor critical, on battery and with everything failing. */
        s = chargeCycle(&bm, &k, 10, 0, 0, 2, NO_CHARGE, error);
        CHECK(!s.charge_known && s.percent == -1 && !s.critical && !warns(&s) && !s.fully_charged);
        s = chargeCycle(&bm, &k, 70, 0, 0, 2, 0, error);
        CHECK(!s.charge_known && s.percent == -1 && !s.critical && !warns(&s));
        /* A miss on battery, then recovery. */
        s = chargeCycle(&bm, &k, 100, 57, 0, 2, ALL, error);
        CHECK(s.percent == 57 && s.charge_state == BmChargeFresh);
        s = chargeCycle(&bm, &k, 160, 0, 0, 2, NO_CHARGE, error);
        CHECK(s.charge_known && s.percent == 57 && !s.critical && !warns(&s) && s.charge_state == BmChargeHeld);
        s = chargeCycle(&bm, &k, 220, 56, 0, 2, ALL, error);
        CHECK(s.percent == 56 && s.charge_state == BmChargeFresh);
        /* Every field missing: the battery is still installed. */
        s = chargeCycle(&bm, &k, 280, 0, 0, 0, 0, error);
        CHECK(s.present && s.percent == 56 && !s.critical);
        /* Repeated misses on battery: held for 180 s, then at most 10 % with a warning, never critical. */
        s = chargeCycle(&bm, &k, 400, 0, 0, 2, NO_CHARGE, error);
        CHECK(s.percent == 56 && !warns(&s));
        s = chargeCycle(&bm, &k, 401, 0, 0, 2, NO_CHARGE, error);
        CHECK(s.percent == 10 && s.charge_state == BmChargeExpired && warns(&s) && !s.critical);
        s = chargeCycle(&bm, &k, 90000, 0, 0, 2, NO_CHARGE, error);
        CHECK(s.percent == 10 && !s.critical);
        s = chargeCycle(&bm, &k, 90060, 55, 0, 2, ALL, error);
        CHECK(s.percent == 55 && !warns(&s));
        /* A long sleep and one miss: held for that cycle only. */
        s = chargeCycle(&bm, &k, 120000, 0, 0, 2, NO_CHARGE, error);
        CHECK(s.percent == 55 && !s.critical);
        s = chargeCycle(&bm, &k, 120060, 0, 0, 2, NO_CHARGE, error);
        CHECK(s.percent == 10 && !s.critical);
    }
}

static void test_charge_kept_on_power(void)
{
    Tb710fuBattmgr bm;
    Tb710fuChargeKeeper k = {0};
    Tb710fuBatterySnapshot s;
    tb710fu_battmgr_init(&bm);
    s = chargeCycle(&bm, &k, 0, 100, 1, 1, ALL, 0);
    CHECK(s.fully_charged);
    s = chargeCycle(&bm, &k, 60, 0, 1, 1, NO_CHARGE, 0);
    CHECK(s.percent == 100 && s.fully_charged && !s.critical);
    /* Expired while charging: the number stays, but it no longer proves a full battery. */
    s = chargeCycle(&bm, &k, 300, 0, 1, 1, NO_CHARGE, 0);
    CHECK(s.percent == 100 && !s.fully_charged && !warns(&s));
    s = chargeCycle(&bm, &k, 360, 0, 1, 4, NO_CHARGE, 0);
    CHECK(s.percent == 100 && s.fully_charged);
    /* A weak port that lets the battery drain, power that is no longer read, and unplugging. */
    s = chargeCycle(&bm, &k, 420, 0, 1, 2, NO_CHARGE, 0);
    CHECK(s.percent == 10 && !s.critical);
    s = chargeCycle(&bm, &k, 430, 0, 1, 1, NO_CHARGE & ~(1 << BmStatus), 0);
    CHECK(s.percent == 10);  /* the old "discharging" stays */
    s = chargeCycle(&bm, &k, 440, 0, 1, 1, NO_CHARGE, 0);
    CHECK(s.percent == 100);
    s = chargeCycle(&bm, &k, 450, 0, 1, 1, NO_CHARGE & ~(1 << BmStatus), 0);
    CHECK(s.charging && s.percent == 10);  /* an old "charging" proves nothing */
    s = chargeCycle(&bm, &k, 480, 0, 1, 1, 0, 0);
    CHECK(s.external && s.percent == 10 && !s.critical);
    s = chargeCycle(&bm, &k, 540, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 10 && warns(&s) && !s.critical);
}

static void test_charge_really_low(void)
{
    Tb710fuBattmgr bm;
    Tb710fuChargeKeeper k = {0};
    Tb710fuBatterySnapshot s;
    tb710fu_battmgr_init(&bm);
    for (int percent = 12; percent >= 0; --percent) {
        s = chargeCycle(&bm, &k, (uint64_t)(12 - percent) * 60, percent, 0, 2, ALL, 0);
        CHECK(s.percent == percent && warns(&s) == (percent <= 10) && s.critical == (percent <= 2));
    }
    /* A fall behind a miss is seen with the next reading. */
    s = chargeCycle(&bm, &k, 1000, 4, 0, 2, ALL, 0);
    s = chargeCycle(&bm, &k, 1060, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 4 && warns(&s) && !s.critical);
    s = chargeCycle(&bm, &k, 1120, 2, 0, 2, ALL, 0);
    CHECK(s.critical);
    /* A critical level that was read is not cleared by a miss, however long, but by external power. */
    s = chargeCycle(&bm, &k, 1180, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 2 && s.critical);
    s = chargeCycle(&bm, &k, 9000, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 2 && s.critical);
    s = chargeCycle(&bm, &k, 9060, 0, 1, 1, NO_CHARGE, 0);
    CHECK(!s.critical);
    s = chargeCycle(&bm, &k, 9120, 0, 0, 2, NO_CHARGE, 0);
    CHECK(!s.critical && warns(&s));
    /* A lost link clears the codec, not the last reading. */
    s = chargeCycle(&bm, &k, 9200, 80, 0, 2, ALL, 0);
    tb710fu_battmgr_init(&bm);
    s = chargeCycle(&bm, &k, 9260, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 80 && !s.critical);
    /* A negative answer is not a reading. */
    s = chargeCycle(&bm, &k, 9300, -1, 0, 2, ALL, 0);
    CHECK(s.percent == 80 && !s.critical);
}

static void test_measured_power(void)
{
    Tb710fuBattmgr bm;
    Tb710fuBatterySnapshot s;
    tb710fu_battmgr_init(&bm);
    tb710fu_battmgr_refresh(&bm, 1);
    runCycle(&bm, 0);
    /* Wall PD: neither zero watts nor the 3 A maximum is a measurement. */
    bm.value[BmUsbVoltage] = 8563000;
    bm.value[BmUsbCurrent] = 0;
    bm.value[BmUsbLimit] = 200000;
    bm.value[BmVoltage] = 4129000;
    bm.value[BmCurrent] = -4823000;
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(s.charging && s.battery_power_valid && s.current_ma == 4823);
    CHECK(s.adapter_mv == 8563 && !s.usb_power_valid && s.usb_max_ua == 3000000);
    CHECK(s.source_watts == -1 && s.pd_verified == -1 && s.input_suspended == -1);
    /* SDP: input is positive while the battery discharges. */
    bm.value[BmUsbAdapter] = 1;
    bm.value[BmUsbVoltage] = 4963000;
    bm.value[BmUsbCurrent] = 353000;
    bm.value[BmCurrent] = 1524000;
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(s.external && !s.charging && s.current_ma == -1524 && s.battery_power_valid);
    CHECK(s.usb_power_valid && s.adapter_ma == 353 && s.adapter_mv == 4963);
    bm.valid &= ~((1u << BmUsbOnline) | (1u << BmCurrent));
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(s.external_known && s.external && !s.usb_power_valid && !s.battery_power_valid);
}

static void test_pd_input_and_net_discharge(void)
{
    Tb710fuBattmgr bm;
    Tb710fuBatterySnapshot s;
    tb710fu_battmgr_init(&bm);
    tb710fu_battmgr_refresh(&bm, 1);
    runCycle(&bm, 0);
    bm.value[BmUsbType] = 1;  /* USB class differs from the adapter type. */
    bm.value[BmUsbCurrent] = 500000;
    bm.value[BmUsbMax] = 500000;
    bm.value[BmUsbLimit] = 500000;
    bm.value[BmCurrent] = 700000;
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(s.external && !s.charging && s.current_ma == -700);
    CHECK(s.adapter_type == 6 && s.source_watts == -1);
    CHECK(s.adapter_ma == 500 && s.usb_max_ua == 500000 && s.usb_limit_ua == 500000);
    CHECK(s.pd_verified == -1);

    bm.value[BmCurrent] = -700000;
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(s.charging);  /* Standard PD can charge without vendor verification. */
    CHECK(s.charging && s.input_suspended == -1);
}

static void test_error_retention_and_timeout(void)
{
    /* Cycle A: the charger is unplugged (USB online 0, status 2). */
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    tb710fu_battmgr_refresh(&bm, 1);
    for (unsigned guard = 0; guard < 64; ++guard) {
        uint8_t out[TB710FU_BATTMGR_REQUEST_BYTES];
        const uint32_t n = tb710fu_battmgr_next(&bm, out);
        if (!n) break;
        const uint32_t opcode = get32(out + 8), property = get32(out + 16);
        const Answer *found = NULL;
        for (unsigned i = 0; i < sizeof kAnswers / sizeof kAnswers[0]; ++i)
            if (kAnswers[i].opcode == opcode && kAnswers[i].property == property) { found = &kAnswers[i]; break; }
        CHECK(found != NULL);
        if (!found) break;
        uint32_t value = found->value;
        if (opcode == TB710FU_BATTMGR_OP_USB_GET && property == 0) value = 0;  /* unplugged */
        if (opcode == TB710FU_BATTMGR_OP_BATTERY_GET && property == 0) value = 2;  /* discharging */
        uint8_t reply[24];
        frame(reply, opcode, property, value, 0);
        if (tb710fu_battmgr_receive(&bm, reply, 24) == BmCycleDone) break;
    }
    CHECK(bm.cycles_done == 1);
    Tb710fuBatterySnapshot a;
    memset(&a, 0, sizeof a);
    tb710fu_battmgr_snapshot(&bm, &a);
    CHECK(a.external_known == 1);
    CHECK(a.external == 0);
    CHECK(a.charging == 0);

    /* Cycle B: the USB-online request is never answered and the owner's timer gives up on it. The known
     * disconnect must survive: a timed-out field is unknown, not a disconnect. */
    tb710fu_battmgr_refresh(&bm, 0);
    unsigned skipped = 0;
    for (unsigned guard = 0; guard < 96; ++guard) {
        uint8_t out[TB710FU_BATTMGR_REQUEST_BYTES];
        const uint32_t n = tb710fu_battmgr_next(&bm, out);
        if (!n) break;
        const uint32_t opcode = get32(out + 8), property = get32(out + 16);
        if (opcode == TB710FU_BATTMGR_OP_USB_GET && property == 0 && !skipped) {
            skipped = 1;
            tb710fu_battmgr_timeout(&bm);   /* the field is skipped, the cycle continues */
            CHECK(bm.last_timeout == BmUsbOnline);
            continue;
        }
        const Answer *found = NULL;
        for (unsigned i = 0; i < sizeof kAnswers / sizeof kAnswers[0]; ++i)
            if (kAnswers[i].opcode == opcode && kAnswers[i].property == property) { found = &kAnswers[i]; break; }
        CHECK(found != NULL);
        if (!found) break;
        uint8_t reply[24];
        frame(reply, opcode, property, found->value, 0);
        if (tb710fu_battmgr_receive(&bm, reply, 24) == BmCycleDone) break;
    }
    CHECK(skipped == 1);
    CHECK(bm.cycles_done == 2);
    CHECK(bm.timeouts >= 1);
    Tb710fuBatterySnapshot s;
    memset(&s, 0, sizeof s);
    tb710fu_battmgr_snapshot(&bm, &s);
    CHECK(s.external_known == 1);
    CHECK(s.external == 0);   /* the earlier disconnect survived the timeout */
    CHECK(s.status_known == 1);
}

static void test_notification_and_enable(void)
{
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    uint8_t enable[TB710FU_BATTMGR_ENABLE_BYTES];
    CHECK(tb710fu_battmgr_enable_request(enable) == TB710FU_BATTMGR_ENABLE_BYTES);
    CHECK(get32(enable + 8) == TB710FU_BATTMGR_OP_REQUEST_NOTIFICATION);
    CHECK(get32(enable + 20) == 1);
    CHECK(get32(enable + 24) == 100);
    uint8_t reply[24];
    frame(reply, TB710FU_BATTMGR_OP_REQUEST_NOTIFICATION, 0, 0, 0);
    CHECK(tb710fu_battmgr_receive(&bm, reply, 24) == BmEnabled);
    CHECK(bm.enabled == 1);

    frame(reply, TB710FU_BATTMGR_OP_NOTIFICATION, 0, 0, 0);
    reply[4] = (uint8_t)TB710FU_BATTMGR_TYPE_NOTIFY;
    CHECK(tb710fu_battmgr_receive(&bm, reply, 24) == BmNotified);
    CHECK(bm.notifications == 1);
    CHECK(bm.cursor == 0);  /* a notification starts the cycle at once */
}

static void test_notification_info_is_slow(void)
{
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    bm.valid = 1u << BmFull;  /* the slow set is known, so an ordinary cycle skips it */
    tb710fu_battmgr_refresh(&bm, 0);
    CHECK(bm.slow_due == 0);
    uint8_t note[24];
    frame(note, TB710FU_BATTMGR_OP_NOTIFICATION, 0, 0, 0);
    note[4] = (uint8_t)TB710FU_BATTMGR_TYPE_NOTIFY;
    note[12] = 0x81;  /* battery information changed: model, design/full capacity, cycle count */
    CHECK(tb710fu_battmgr_receive(&bm, note, 16) == BmNotified);
    CHECK(bm.refresh_wanted == 2);  /* the cycle that follows also reads the slow fields */
    note[12] = 0x80;
    CHECK(tb710fu_battmgr_receive(&bm, note, 16) == BmNotified);
    CHECK(bm.refresh_wanted == 2);
    /* a status notification (0x80) asks for an ordinary cycle only */
    bm.refresh_wanted = 0;
    note[12] = 0x80;
    CHECK(tb710fu_battmgr_receive(&bm, note, 16) == BmNotified);
    CHECK(bm.refresh_wanted == 1);
}

static void test_ignores_foreign_and_malformed(void)
{
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    uint8_t foreign[24] = {0};
    foreign[0] = 9;  /* not owner 32778 */
    CHECK(tb710fu_battmgr_receive(&bm, foreign, 24) == BmIgnored);
    uint8_t tiny[4] = {0};
    CHECK(tb710fu_battmgr_receive(&bm, tiny, 4) == BmIgnored);
    uint8_t usbAnswer[24];
    frame(usbAnswer, TB710FU_BATTMGR_OP_USB_GET, 5, 0, 0);
    CHECK(tb710fu_battmgr_receive(&bm, usbAnswer, 24) == BmIgnored);  /* nothing in flight */
    CHECK(bm.ignored == 3);
}

static void test_input_limit_policy(void)
{
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    bm.sdp_limit_ua = 900000;  /* usb-sdp-ma=900 */
    tb710fu_battmgr_refresh(&bm, 0);
    runCycle(&bm, 0);
    /* the answered limit is 2 A, above 900 mA, so nothing is due */
    CHECK(bm.limit_due == 0);
    CHECK(bm.limit_sets == 0);

    Tb710fuBattmgr low;
    tb710fu_battmgr_init(&low);
    low.sdp_limit_ua = 900000;
    tb710fu_battmgr_refresh(&low, 0);
    for (unsigned guard = 0; guard < 64; ++guard) {
        uint8_t out[TB710FU_BATTMGR_REQUEST_BYTES];
        const uint32_t n = tb710fu_battmgr_next(&low, out);
        if (!n) break;
        if (get32(out + 8) == TB710FU_BATTMGR_OP_USB_SET) {
            uint8_t reply[24];
            frame(reply, TB710FU_BATTMGR_OP_USB_SET, 5, 0, 0);
            CHECK(tb710fu_battmgr_receive(&low, reply, 24) == BmAnswer);
            continue;
        }
        const uint32_t opcode = get32(out + 8), property = get32(out + 16);
        const Answer *found = NULL;
        for (unsigned i = 0; i < sizeof kAnswers / sizeof kAnswers[0]; ++i)
            if (kAnswers[i].opcode == opcode && kAnswers[i].property == property) { found = &kAnswers[i]; break; }
        CHECK(found != NULL);
        if (!found) break;
        uint8_t reply[24];
        /* SDP with a 500 mA limit: the policy must ask for 900 mA */
        uint32_t value = found->value;
        if (property == 6 || property == 7) value = 1;  /* SDP adapter */
        if (property == 5) value = 500000;
        frame(reply, opcode, property, value, 0);
        tb710fu_battmgr_receive(&low, reply, 24);
        if (low.limit_due) break;
    }
    CHECK(low.limit_due == 900000 || low.limit_sets > 0);
}

static void test_zero_limit_never_writes(void)
{
    Tb710fuBattmgr bm;
    tb710fu_battmgr_init(&bm);
    tb710fu_battmgr_refresh(&bm, 0);
    runCycle(&bm, 0);
    uint8_t out[TB710FU_BATTMGR_REQUEST_BYTES];
    CHECK(tb710fu_battmgr_next(&bm, out) == 0);
    CHECK(bm.limit_due == 0);
    CHECK(bm.limit_sets == 0);
}

int main(void)
{
    printf("TB710FU battery codec host test\n");
    test_full_cycle();
    test_unknown_capacity();
    test_charge_kept();
    test_charge_kept_on_power();
    test_charge_really_low();
    test_measured_power();
    test_pd_input_and_net_discharge();
    test_error_retention_and_timeout();
    test_notification_and_enable();
    test_notification_info_is_slow();
    test_ignores_foreign_and_malformed();
    test_input_limit_policy();
    test_zero_limit_never_writes();
    if (failures) {
        printf("result: %d check(s) failed\n", failures);
        return 1;
    }
    printf("result: all checks passed\n");
    return 0;
}
