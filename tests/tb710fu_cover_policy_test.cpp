// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../package/Tb710fuInput/Tb710fuStandby.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using P = Tb710fuCoverPolicy;
static constexpr uint64_t ms = 1000000ull;

int main()
{
    // Unknown sensor, and closed at start: never a close.
    P p{};
    for (uint64_t t = 1; t < 10000 * ms; t += 50 * ms) {
        assert(p.step(-1, -1, t) == P::None);
        assert(p.step(1, -1, t) == P::None);
    }
    // First real open is published, once.
    assert(p.step(0, -1, 1) == P::Open);
    assert(p.step(0, 0, 2) == P::None);
    // A close is published once, after the delay.
    assert(p.step(1, 0, 1000 * ms) == P::None);
    assert(p.step(1, 0, 2499 * ms) == P::None);
    assert(p.step(1, 0, 2500 * ms) == P::Close);
    assert(p.step(1, 1, 9000 * ms) == P::None);
    assert(p.step(0, 1, 9001 * ms) == P::Open);
    // A short close is dropped and the delay starts again.
    assert(p.step(1, 0, 10000 * ms) == P::None);
    assert(p.step(0, 0, 11000 * ms) == P::None);
    assert(p.step(1, 0, 11100 * ms) == P::None);
    assert(p.step(1, 0, 12000 * ms) == P::None);
    assert(p.step(1, 0, 12600 * ms) == P::Close);
    // Power key with the cover closed resets published to -1: no new sleep until it opens.
    for (uint64_t t = 13000 * ms; t < 30000 * ms; t += 50 * ms) assert(p.step(1, -1, t) == P::None);
    assert(p.step(0, -1, 30000 * ms) == P::Open);

    static_assert(sizeof(Tb710fuRpmhRecord) == 32, "Linux struct sleep_stats");
    char n[5];
    assert((Tb710fuRpmhRecord{0x64736f61u, 0, 0, 0, 0}.name(n)) && !std::strcmp(n, "aosd"));
    assert((Tb710fuRpmhRecord{0x00726464u, 0, 0, 0, 0}.name(n)) && !std::strcmp(n, "ddr"));
    assert((Tb710fuRpmhRecord{0x20726464u, 0, 0, 0, 0}.name(n)) && !std::strcmp(n, "ddr"));
    assert(!(Tb710fuRpmhRecord{0u, 0, 0, 0, 0}.name(n)));
    assert(!(Tb710fuRpmhRecord{0xffffffffu, 0, 0, 0, 0}.name(n)));
    std::puts("PASS cover policy and AOSS record names");
}
