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

static int cellMv = 3700, cellMa = 900;  /* discharge positive, as the firmware reports it */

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
                               field == BmStatus ? (uint32_t)status : field == BmPresent ? 1u :
                               field == BmVoltage ? (uint32_t)(cellMv * 1000) :
                               field == BmCurrent ? (uint32_t)(cellMa * 1000) : 0u;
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

static void notify(Tb710fuBattmgr *bm)
{
    uint8_t message[16] = {0};
    message[0] = (uint8_t)TB710FU_BATTMGR_OWNER; message[1] = (uint8_t)(TB710FU_BATTMGR_OWNER >> 8);
    message[4] = TB710FU_BATTMGR_TYPE_NOTIFY; message[8] = TB710FU_BATTMGR_OP_NOTIFICATION; message[12] = 0x80;
    CHECK(tb710fu_battmgr_receive(bm, message, 16) == BmNotified);
}

static void test_charge_kept(void)
{
    for (int error = 0; error < 2; ++error) {
        Tb710fuBattmgr bm;
        Tb710fuChargeKeeper k = {0};
        Tb710fuBatterySnapshot s;
        uint64_t t = 1000;  /* awake time: a sleep does not move it */
        cellMv = 3700;
        tb710fu_battmgr_init(&bm);
        /* Before the first reading: neither 0 % nor critical. */
        s = chargeCycle(&bm, &k, t, 0, 0, 2, NO_CHARGE, error);
        CHECK(!s.charge_known && s.percent == -1 && !s.critical && !warns(&s) && !s.fully_charged);
        s = chargeCycle(&bm, &k, t += 60, 0, 0, 2, 0, error);
        CHECK(!s.charge_known && s.percent == -1 && !s.critical && !warns(&s));
        s = chargeCycle(&bm, &k, t += 60, 57, 0, 2, ALL, error);
        CHECK(s.percent == 57 && s.charge_state == BmChargeFresh);
        /* A long sleep, then one, two and many missed cycles, with extra cycles from notifications. */
        for (int miss = 0; miss < 2000; ++miss) {
            if (miss % 3 == 1) { notify(&bm); t += 2; } else { t += 60; }
            s = chargeCycle(&bm, &k, t, 0, 0, 2, miss % 5 == 4 ? 0 : NO_CHARGE, error);
            CHECK(s.present && s.charge_known && s.percent == 57 && !s.critical && !warns(&s));
            CHECK(s.charge_state == BmChargeKept);
        }
        s = chargeCycle(&bm, &k, t += 60, 31, 0, 2, ALL, error);
        CHECK(s.percent == 31 && s.charge_state == BmChargeFresh && !warns(&s));
        /* A negative answer is not a reading. */
        s = chargeCycle(&bm, &k, t += 60, -1, 0, 2, ALL, error);
        CHECK(s.percent == 31 && !s.critical);
    }
}

/* The driver publishes nothing while the link is down; the codec starts afresh when it is back. */
static void test_charge_link_outage(void)
{
    for (int online = 0; online < 2; ++online) {
        const int status = online ? 1 : 2, before = online ? 100 : 80;
        Tb710fuBattmgr bm;
        Tb710fuChargeKeeper k = {0};
        Tb710fuBatterySnapshot s;
        cellMv = 3700;
        tb710fu_battmgr_init(&bm);
        s = chargeCycle(&bm, &k, 100, before, online, status, ALL, 0);
        CHECK(s.percent == before && s.fully_charged == online);
        tb710fu_battmgr_init(&bm);
        s = chargeCycle(&bm, &k, 9000, 0, online, status, NO_CHARGE, 0);
        CHECK(s.percent == before && s.external == online && s.fully_charged == online && !s.critical && !warns(&s));
        s = chargeCycle(&bm, &k, 9060, 41, online, status, ALL, 0);
        CHECK(s.percent == 41 && s.charge_state == BmChargeFresh && !s.fully_charged);
    }
}

static void test_charge_cutoff(void)
{
    Tb710fuBattmgr bm;
    Tb710fuChargeKeeper k = {0};
    Tb710fuBatterySnapshot s;
    tb710fu_battmgr_init(&bm);
    /* A real fall: warn at 10 %, critical at 2 %, whatever the voltage says. */
    for (int percent = 12; percent >= 0; --percent) {
        cellMv = percent & 1 ? 3000 : 3700;
        s = chargeCycle(&bm, &k, (uint64_t)(12 - percent) * 60, percent, 0, 2, ALL, 0);
        CHECK(s.percent == percent && warns(&s) == (percent <= 10) && s.critical == (percent <= 2));
    }
    /* A critical level that was read survives misses; external power ends it. */
    cellMv = 3700;
    s = chargeCycle(&bm, &k, 5000, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 0 && s.critical);
    s = chargeCycle(&bm, &k, 5060, 0, 1, 1, NO_CHARGE, 0);
    CHECK(!s.critical && !warns(&s));
    s = chargeCycle(&bm, &k, 5120, 0, 0, 2, NO_CHARGE, 0);
    CHECK(!s.critical && warns(&s));

    /* 3 %, then no readings. Above the cut-off nothing changes. */
    s = chargeCycle(&bm, &k, 6000, 3, 0, 2, ALL, 0);
    cellMv = 3101;
    for (int n = 1; n < 100; ++n) {
        s = chargeCycle(&bm, &k, 6000 + (uint64_t)n * 60, 0, 0, 2, NO_CHARGE, 0);
        CHECK(s.percent == 3 && warns(&s) && !s.critical);
    }
    /* At the cut-off: not on one measurement, nor on two from a notification, nor after a recovery between them. */
    cellMv = 3100;
    s = chargeCycle(&bm, &k, 13000, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 3 && !s.critical);
    notify(&bm);
    s = chargeCycle(&bm, &k, 13002, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 3 && !s.critical);
    cellMv = 3300;
    s = chargeCycle(&bm, &k, 13030, 0, 0, 2, NO_CHARGE, 0);
    cellMv = 3090;
    s = chargeCycle(&bm, &k, 13060, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 3 && !s.critical);
    s = chargeCycle(&bm, &k, 13120, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 2 && s.critical && s.charge_state == BmChargeCutoff);
    /* It stays when the load drops, and ends with a reading or external power. */
    cellMv = 3400;
    s = chargeCycle(&bm, &k, 13180, 0, 0, 2, NO_CHARGE, 0);
    CHECK(s.percent == 2 && s.critical);
    s = chargeCycle(&bm, &k, 13240, 0, 1, 1, NO_CHARGE, 0);
    CHECK(s.percent == 3 && !s.critical);
    s = chargeCycle(&bm, &k, 13300, 5, 0, 2, ALL, 0);
    CHECK(s.percent == 5 && !s.critical);

    /* Every condition is needed, and has to be read in this cycle. */
    static const struct { int mv, ma, online, status; uint32_t answered; } no[] = {
        {3000, 900, 1, 2, NO_CHARGE}, {3000, 900, 0, 3, NO_CHARGE}, {3000, 149, 0, 2, NO_CHARGE},
        {3000, -900, 0, 2, NO_CHARGE}, {0, 900, 0, 2, NO_CHARGE},
        {3000, 900, 0, 2, NO_CHARGE & ~(1 << BmVoltage)}, {3000, 900, 0, 2, NO_CHARGE & ~(1 << BmCurrent)},
        {3000, 900, 0, 2, NO_CHARGE & ~(1 << BmStatus)}, {3000, 900, 0, 2, NO_CHARGE & ~(1 << BmUsbOnline)},
    };
    for (unsigned i = 0; i < sizeof no / sizeof no[0]; ++i) {
        cellMv = no[i].mv; cellMa = no[i].ma;
        for (int n = 0; n < 5; ++n) {
            s = chargeCycle(&bm, &k, 20000 + i * 1000 + (uint64_t)n * 60, 0, no[i].online, no[i].status, no[i].answered, 0);
            CHECK(s.percent == 5 && !s.critical);
        }
    }
    cellMa = 900;
    /* An old high value: the measured cut-off warns, but never becomes critical. */
    s = chargeCycle(&bm, &k, 40000, 57, 0, 2, ALL, 0);
    cellMv = 3050;
    for (int n = 0; n < 50; ++n) {
        s = chargeCycle(&bm, &k, 40060 + (uint64_t)n * 60, 0, 0, 2, NO_CHARGE, 0);
        CHECK(!s.critical && s.percent == (n ? 10 : 57) && warns(&s) == (n > 0));
    }
    cellMv = 3700;
    s = chargeCycle(&bm, &k, 50000, 56, 0, 2, ALL, 0);
    CHECK(s.percent == 56 && !warns(&s));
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
    test_charge_link_outage();
    test_charge_cutoff();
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
