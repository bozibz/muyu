// SPDX-License-Identifier: BSD-2-Clause-Patent
// In-process compatibility check. No Bluetooth, IOKit or device operations.
#include "../../PenForce.h"
#include "../../../../drivers/board/muyu/touch/PenWire.h"
#include <cassert>
#include <cstdio>

using namespace muyutouch::stylus;

namespace {
struct MockDriver {
    o81::Mailbox mailbox{};
    uint64_t now = 0;
    unsigned writes = 0;
};

bool submit(void *ctx, const uint8_t *data, size_t len)
{
    auto *driver = static_cast<MockDriver *>(ctx);
    if (!driver) return false;
    ++driver->writes;
    return driver->mailbox.submit(data, len, driver->now);
}

unsigned checkModel(int type)
{
    static_assert(MUYU_PEN_FORCE_MESSAGE_BYTES == o81::kForceSize);
    static_assert(MUYU_PEN_FORCE_BYTES == 14);
    const uint8_t ref[] = {5, 1};
    MockDriver driver{};
    MuyuPenForce bridge{};
    driver.mailbox.revision = UINT64_C(0x1234567890abcde);
    uint64_t t = UINT64_C(0x1234567890abcde0);
    const uint64_t ticket = driver.mailbox.revision;
    assert(driver.mailbox.open(ticket, type, t));
    assert(muyu_pen_force_begin(&bridge, true, true, ticket, type, 1));
    const auto generation = bridge.generation;
    assert(muyu_pen_force_reference(&bridge, generation, 0, ref, sizeof ref, true));
    assert(muyu_pen_force_confirm(&bridge, generation, ticket, true));
    const auto max = pressureMax(o81::modelFor(type));
    assert(max == (type == 1 ? 8191u : 16383u));
    uint8_t payload[15] = {5};
    const auto send = [&](size_t length) {
        return muyu_pen_force_send(&bridge, generation, type, ticket, t,
                                   payload, length, submit, &driver);
    };
    // HID's leading ID never appears on the BLE Report characteristic.
    for (unsigned n = 0; n <= sizeof payload; ++n)
        if (n != 14) assert(send(n) == MUYU_FORCE_BAD_INPUT);
    payload[0] = 0;
    payload[1] = uint8_t((max + 1u) >> 8);
    assert(send(14) == MUYU_FORCE_BAD_INPUT);
    assert(!driver.writes);

    for (unsigned v = 1; v <= max; ++v) {
        payload[0] = uint8_t(v);
        payload[1] = uint8_t(v >> 8);
        driver.now = ++t + o81::kForceAgeNs - 1;
        assert(send(14) == MUYU_FORCE_SENT);
        const auto batch = driver.mailbox.take();
        assert(batch.value == v && batch.sampleNs == t && !batch.releaseNs);
    }
    // Keep the simulated monotonic clock increasing at the age boundary.
    t = driver.now + 1;
    driver.now = t;
    payload[0] = payload[1] = 0;
    assert(send(14) == MUYU_FORCE_SENT);
    const auto lift = driver.mailbox.take();
    assert(lift.releaseNs == t && !lift.value && !lift.sampleNs);
    assert(driver.writes == max + 1u);
    driver.now = ++t + o81::kForceAgeNs;
    assert(send(14) == MUYU_FORCE_WRITE_FAILED);

    t = ++driver.now;
    assert(muyu_pen_force_send(&bridge, generation, type, ticket, t,
                               payload, 14, submit, nullptr) == MUYU_FORCE_WRITE_FAILED);
    driver.mailbox.revoke();
    t = ++driver.now;
    assert(send(14) == MUYU_FORCE_WRITE_FAILED);
    assert(driver.mailbox.open(driver.mailbox.revision, type, t));
    t = ++driver.now;
    assert(send(14) == MUYU_FORCE_WRITE_FAILED); // stale publisher after reopen
    assert(!driver.mailbox.take().releaseNs);
    assert(muyu_pen_force_clear(&bridge));
    assert(send(14) == MUYU_FORCE_IGNORED);
    return max + 1;
}
} // namespace

int main()
{
    const unsigned total = checkModel(MUYU_PEN_SCAN_M80P) + checkModel(MUYU_PEN_SCAN_P81C);
    std::printf("Pressure bridge and kernel mailbox passed for %u values, expiry and revocation\n", total);
    return 0;
}
