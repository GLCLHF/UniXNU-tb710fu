// SPDX-License-Identifier: BSD-2-Clause-Patent
// Power key interrupt arming (Tb710fuStandby.h) and ArmCpu's choice between poll, WFI and power-down.
#include "../package/Tb710fuInput/Tb710fuStandby.h"
#include "ArmCpuSleep.h"
#include <cassert>
#include <cstdio>
#include <vector>

using Key = Tb710fuKeyIrq;

struct Model {
    uint8_t reg[256] = {};
    uint32_t pdc[0x1004 / 4] = {}, channel[0x10c / 4] = {};
    int failAt = -1, access = 0;
    std::vector<uint8_t> writes;
    bool fail() { return access++ == failAt; }
    int read8(uint8_t r, uint8_t *v) { if (fail()) return 1; *v = reg[r]; return 0; }
    int write8(uint8_t r, uint8_t v)
    {
        if (fail()) return 1;
        writes.push_back(r);
        if (r == Key::kEnableSet) reg[r] |= v; else reg[r] = v;
        return 0;
    }
    void channelWrite(uint32_t o, uint32_t v) { channel[o / 4] = v; }
    uint32_t pdcRead(uint32_t o) { return pdc[o / 4]; }
    void pdcWrite(uint32_t o, uint32_t v) { pdc[o / 4] = v; }
    uint32_t pin[4] = {};
    uint32_t pinRead(uint32_t o) { return pin[o / 4]; }
    void pinWrite(uint32_t o, uint32_t v) { pin[o / 4] = v; }
};

static void arming()
{
    for (const uint32_t version : {0x30200u, 0x30000u}) {
        Model m;
        m.reg[Key::kSetType] = 0x40; m.reg[Key::kPolarityHigh] = 0x40; m.reg[Key::kPolarityLow] = 0xc0;
        m.pdc[Key::kPdcVersion / 4] = version;
        m.pdc[0x114 / 4] = 0x13; m.pdc[0x10 / 4] = 0x80; m.pdc[0x110 / 4] = 0x55; m.pdc[0x118 / 4] = 0x66;
        assert(Key::arm(m) == 0);
        // Only bit 7 changes, and only the press edge is selected.
        assert(m.reg[Key::kSetType] == 0xc0 && m.reg[Key::kPolarityHigh] == 0xc0 && m.reg[Key::kPolarityLow] == 0x40);
        assert(m.reg[Key::kEnableSet] == 0x80 && m.channel[Key::kAccEnable / 4] == 1);
        assert(m.writes[m.writes.size() - 2] == Key::kLatchedClear && m.writes.back() == Key::kEnableSet);
        assert(m.pdc[0x114 / 4] == (version >= 0x30200u ? 0x1cu : 0x14u));
        assert(m.pdc[0x10 / 4] == (version >= 0x30200u ? 0x80u : 0x82u));
        assert(m.pdc[0x110 / 4] == 0x55 && m.pdc[0x118 / 4] == 0x66);
    }
    for (int at = 0; at < 9; ++at) {
        Model m;
        m.pdc[Key::kPdcVersion / 4] = 0x30200;
        m.failAt = at;
        assert(Key::arm(m) != 0 && !(m.reg[Key::kEnableSet] & Key::kKey));
    }
    Model dead;
    dead.pdc[Key::kPdcVersion / 4] = UINT32_MAX;
    assert(Key::arm(dead) == 7 && !dead.reg[Key::kEnableSet]);
}

static void coverArming()
{
    using Cover = Tb710fuCoverIrq;
    const uint32_t config = (0x110u + 4u * 109u) / 4u, bank = (0x10u + 4u * 3u) / 4u;
    for (const uint32_t version : {0x30200u, 0x30000u}) {
        Model m;
        m.pdc[Key::kPdcVersion / 4] = version;
        m.pin[2] = 0x3c0u & ~Cover::kWakeEnable;
        assert(Cover::arm(m) == 0 && m.pin[2] == 0x3c0u && m.pin[0] == 0 && m.pin[1] == 0);
        assert(m.pdc[config] == (version >= 0x30200u ? 0xeu : 0x6u));
        assert(m.pdc[bank] == (version >= 0x30200u ? 0u : 1u << 13));
    }
    Model absent;
    absent.pdc[Key::kPdcVersion / 4] = 0x30200;
    assert(Cover::arm(absent) == 1 && absent.pdc[config] == 0);
    // Closed cover: both lines are kept, and either is found after a power-down.
    const uint32_t spis[] = {Key::kIntid, Cover::kIntid};
    uint32_t saved[ARMCPU_SLEEP_SPI_WORDS] = {}, keep[ARMCPU_SLEEP_SPI_WORDS], pending[ARMCPU_SLEEP_SPI_WORDS] = {};
    for (const uint32_t id : spis) saved[id / 32] |= 1u << (id % 32);
    armcpu_sleep_keep(saved, spis, 2, keep);
    pending[Cover::kIntid / 32] = 1u << (Cover::kIntid % 32);
    assert(armcpu_sleep_pending_source(pending, keep) == Cover::kIntid);
    armcpu_sleep_keep(saved, spis, 1, keep);
    assert(armcpu_sleep_pending_source(pending, keep) == ARMCPU_SLEEP_SPURIOUS);
}

static void waitChoice()
{
    const uint32_t spis[] = {Key::kIntid};
    uint32_t saved[ARMCPU_SLEEP_SPI_WORDS] = {}, keep[ARMCPU_SLEEP_SPI_WORDS];
    // Not attached, or not selected by the board: nothing armed, so the poll stays and power-down is refused.
    armcpu_sleep_keep(saved, spis, 1, keep);
    assert(!armcpu_sleep_armed(keep));
    saved[Key::kIntid / 32] = 1u << (Key::kIntid % 32);
    armcpu_sleep_keep(saved, spis, 0, keep);
    assert(!armcpu_sleep_armed(keep));
    assert(armcpu_sleep_deep_state(0x40000004u, 0x1000, 1, 0) == 0);
    // Selected: armed with a finite deadline, no tick, and the key is found after a power-down.
    armcpu_sleep_keep(saved, spis, 1, keep);
    assert(armcpu_sleep_armed(keep));
    assert(armcpu_sleep_deep_state(0x40000004u, 0x1000, 0, 0) == 0x40000004u);
    assert(armcpu_sleep_deadline(100, 120, 19200000) == 100 + 120ull * 19200000);
    assert(armcpu_sleep_pending_source(saved, keep) == Key::kIntid);
    const uint32_t none[ARMCPU_SLEEP_SPI_WORDS] = {};
    assert(armcpu_sleep_pending_source(none, keep) == ARMCPU_SLEEP_SPURIOUS);
    // A firmware refusal falls back to WFI.
    assert(armcpu_sleep_deep_after_inline(0x40000004u, -3) == 0);
}

int main()
{
    arming();
    coverArming();
    waitChoice();
    std::puts("PASS power key interrupt arming and sleep wait choice");
}
