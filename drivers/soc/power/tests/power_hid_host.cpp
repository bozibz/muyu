// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host unit tests for MuyuPowerHid.h signed 64-bit IOKit number
// serialization (NetChargeCurrentUA & PackTemperatureCentiC) and MuyuPowerHidService
// 16.16 fixed-point event generation.
#include "hid_sensor_fixture.h"
#include "MuyuPowerHid.h"
#include <limits.h>
#include <string.h>

static struct {
    uint32_t type;
    uint32_t powerType;
    IOFixed value;
} gLastEvent;

IOHIDEvent *IOHIDEvent::temperatureEvent(AbsoluteTime, IOFixed value, IOOptionBits)
{
    gLastEvent = {kIOHIDEventTypeTemperature, 0u, value};
    return new IOHIDEvent();
}

IOHIDEvent *IOHIDEvent::powerEvent(AbsoluteTime, int64_t value, IOHIDPowerType powerType,
                                   IOHIDPowerSubType subType, IOOptionBits)
{
    assert(subType == 0u);
    gLastEvent = {kIOHIDEventTypePower, powerType, IOFixed(value)};
    return new IOHIDEvent();
}

static void checkSigned64Encoding(int32_t sample)
{
    const uint64_t encoded = muyupower::encodeSignedHidNumber64(sample);
    // 64-bit signed readers (CFNumber kCFNumberSInt64Type, ioreg -a, OSNumber::unsigned64BitValue)
    // must recover the exact signed negative value rather than zero-extended 2^32 + sample.
    assert(static_cast<int64_t>(encoded) == static_cast<int64_t>(sample));
    // 32-bit readers (MuyuHidSensor.h: int32_t(number->unsigned32BitValue())) must also match.
    assert(static_cast<int32_t>(static_cast<uint32_t>(encoded)) == sample);
}

int main()
{
    assert(muyupower::kHidSignedNumberBits == 64u);

    // Live z71 discharging case: SM8635 battmgr reports +647000 uA (DischargePositive -> -647000 uA net).
    const int32_t dischargeUa = muyupower::netChargeCurrentUa(647000, false);
    assert(dischargeUa == -647000);
    const uint64_t encodedDischarge = muyupower::encodeSignedHidNumber64(dischargeUa);
    assert(encodedDischarge == 0xFFFFFFFFFFF620A8ULL);
    assert(encodedDischarge == 18446744073708904616ULL);
    assert(static_cast<int64_t>(encodedDischarge) == -647000);
    assert(static_cast<int32_t>(static_cast<uint32_t>(encodedDischarge)) == -647000);

    // Boundary and signed values across full int32_t range.
    for (const int32_t v : {0, 1, -1, 825000, -647000, -1423000, -50, 2800, INT32_MAX, INT32_MIN}) {
        checkSigned64Encoding(v);
    }

    // End-to-end MuyuPowerHidService reading of 64-bit signed NetChargeCurrentUA and PackTemperatureCentiC.
    const int baseObjects = host::objects;
    {
        IOService owner;
        muyu_hid::publish<MuyuPowerHidService>(&owner, muyupower::kBatteryHidSensors);
        assert(owner.clients.size() == 3);

        auto *tempSvc = static_cast<IOHIDEventService *>(owner.clients[0]);
        auto *currSvc = static_cast<IOHIDEventService *>(owner.clients[1]);
        assert(!strcmp(tempSvc->getProduct()->getCStringNoCopy(), "gas gauge battery"));
        assert(!strcmp(currSvc->getProduct()->getCStringNoCopy(), "Battery Current"));

        // Publish negative NetChargeCurrentUA (-647000 uA) as sign-extended 64-bit OSNumber.
        OSNumber *negCurr = new OSNumber(muyupower::encodeSignedHidNumber64(-647000));
        owner.setProperty(muyupower::kHidCurrentKey, negCurr);
        negCurr->release();
        IOHIDEvent *ev = currSvc->copyEvent(kIOHIDEventTypePower, nullptr, 0);
        assert(ev != nullptr);
        ev->release();
        assert(gLastEvent.type == kIOHIDEventTypePower);
        assert(gLastEvent.powerType == 1u);
        assert(gLastEvent.value == muyu_hid::toFixed16_16(-647000, 1000000));
        assert(gLastEvent.value == -42402);

        // Publish positive NetChargeCurrentUA (+825000 uA).
        OSNumber *posCurr = new OSNumber(muyupower::encodeSignedHidNumber64(825000));
        owner.setProperty(muyupower::kHidCurrentKey, posCurr);
        posCurr->release();
        ev = currSvc->copyEvent(kIOHIDEventTypePower, nullptr, 0);
        assert(ev != nullptr);
        ev->release();
        assert(gLastEvent.value == 54067);

        // Publish sub-zero PackTemperatureCentiC (-50 = -0.50 C) as sign-extended 64-bit OSNumber.
        OSNumber *negTemp = new OSNumber(muyupower::encodeSignedHidNumber64(-50));
        owner.setProperty(muyupower::kHidTempKey, negTemp);
        negTemp->release();
        ev = tempSvc->copyEvent(kIOHIDEventTypeTemperature, nullptr, 0);
        assert(ev != nullptr);
        ev->release();
        assert(gLastEvent.type == kIOHIDEventTypeTemperature);
        assert(gLastEvent.value == -32768);
    }
    assert(host::objects == baseObjects);

    puts("power_hid_host: PASS");
    return 0;
}
