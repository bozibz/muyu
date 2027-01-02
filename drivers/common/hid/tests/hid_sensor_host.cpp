// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host tests for MuyuThermalHidService and MuyuPowerHidService: discovery metadata,
// 16.16 fixed-point conversion, stale property removal, and attach/start failure cleanup.
#include "hid_sensor_fixture.h"
#include "MuyuPowerHid.h"
#include "MuyuThermalHid.h"
#include <limits.h>
#include <string.h>

static struct {
    uint32_t type;
    uint32_t powerType;
    IOFixed value;
} lastEvent;

IOHIDEvent *IOHIDEvent::temperatureEvent(AbsoluteTime, IOFixed value, IOOptionBits)
{
    lastEvent = {kIOHIDEventTypeTemperature, 0u, value};
    return new IOHIDEvent();
}

IOHIDEvent *IOHIDEvent::powerEvent(AbsoluteTime, int64_t value, IOHIDPowerType powerType,
                                   IOHIDPowerSubType subType, IOOptionBits)
{
    assert(subType == 0u);
    lastEvent = {kIOHIDEventTypePower, powerType, IOFixed(value)};
    return new IOHIDEvent();
}

struct Expect {
    const char *product;
    const char *key;
    uint32_t page;
    uint32_t usage;
    uint32_t type;
    uint32_t powerType;
    struct {
        int64_t raw;
        IOFixed value;
    } readings[2];
};

static bool matchesEvent(IOHIDEvent *event, const Expect &e, IOFixed expected)
{
    if (!event) return false;
    event->release();
    return lastEvent.type == e.type && lastEvent.powerType == e.powerType && lastEvent.value == expected;
}

template <class Service, unsigned N>
static void checkSuite(const muyu_hid::Sensor (&sensors)[N], const Expect (&expect)[N])
{
    const int baseObjects = host::objects;
    {
        IOService owner;
        muyu_hid::publish<Service>(&owner, sensors);
        assert(owner.clients.size() == N);
        for (unsigned i = 0; i < N; ++i) {
            const Expect &e = expect[i];
            auto *service = static_cast<IOHIDEventService *>(owner.clients[i]);
            assert(!strcmp(service->getProduct()->getCStringNoCopy(), e.product));
            assert(service->getPrimaryUsagePage() == e.page && service->getPrimaryUsage() == e.usage);
            assert(service->getProperty("Built-In") == kOSBooleanTrue);
            assert(service->getProperty("HIDServiceSupport") == kOSBooleanTrue);
            assert(!service->copyEvent(e.type, nullptr, 0));
            for (const auto &r : e.readings) {
                OSNumber *number = new OSNumber(uint64_t(uint32_t(int32_t(r.raw))));
                owner.setProperty(e.key, number);
                number->release();
                assert(matchesEvent(service->copyEvent(e.type, nullptr, 0), e, r.value));
                assert(matchesEvent(service->copyMatchingEvent(nullptr), e, r.value));
                assert(!service->copyEvent(e.type == 15u ? 25u : 15u, nullptr, 0));
            }
            owner.removeProperty(e.key);
            assert(!service->copyEvent(e.type, nullptr, 0));
            assert(!service->copyMatchingEvent(nullptr));
        }
    }
    assert(host::objects == baseObjects);
}

int main()
{
    // Verify pure current-sign helper including INT32_MIN saturation.
    assert(muyupower::netChargeCurrentUa(-540000, false) == 540000);
    assert(muyupower::netChargeCurrentUa(106000, false) == -106000);
    assert(muyupower::netChargeCurrentUa(540000, true) == 540000);
    assert(muyupower::netChargeCurrentUa(INT32_MIN, false) == INT32_MAX);
    assert(muyupower::netChargeCurrentUa(INT32_MIN, true) == INT32_MIN);

    // 16.16 fixed point checks for SM8635 CPU clusters (E/P/Prime), GPU, and battery sensors.
    checkSuite<MuyuThermalHidService>(muyu_thermal::kThermalHidSensors, {
        {"eACC MTR Temp Sensor0", "Cpu0DeciC", 0xff00u, 5u, 15u, 0u, {{407, 2667315}, {-50, -327680}}},
        {"pACC MTR Temp Sensor0", "Cpu1DeciC", 0xff00u, 5u, 15u, 0u, {{389, 2549350}, {-50, -327680}}},
        {"pACC MTR Temp Sensor1", "Cpu2DeciC", 0xff00u, 5u, 15u, 0u, {{421, 2759066}, {-50, -327680}}},
        {"GPU MTR Temp Sensor0", "GpuMaxDeciC", 0xff00u, 5u, 15u, 0u, {{373, 2444493}, {-50, -327680}}},
    });
    checkSuite<MuyuPowerHidService>(muyupower::kBatteryHidSensors, {
        {"gas gauge battery", "PackTemperatureCentiC", 0xff00u, 5u, 15u, 0u, {{2800, 1835008}, {-50, -32768}}},
        {"Battery Current", "NetChargeCurrentUA", 0xff08u, 2u, 25u, 1u, {{825000, 54067}, {-1423000, -93258}}},
        {"Battery Voltage", "PackVoltageUV", 0xff08u, 3u, 25u, 2u, {{3889000, 254870}, {4500000, 294912}}},
    });

    // Edge case: zero/negative perUnit yields 0 without dividing by zero.
    assert(muyu_hid::toFixed16_16(123, 0) == 0);
    assert(muyu_hid::toFixed16_16(123, -10) == 0);

    // Failed attach or start releases timer/object cleanly while sibling sensors stay published.
    for (int *fail : {&host::attachFailAt, &host::startFailAt}) {
        const int baseObjects = host::objects;
        host::attaches = 0;
        host::starts = 0;
        *fail = 2;
        {
            IOService owner;
            muyu_hid::publish<MuyuThermalHidService>(&owner, muyu_thermal::kThermalHidSensors);
            assert(owner.clients.size() == 3);
        }
        *fail = 0;
        assert(host::objects == baseObjects);
    }

    puts("PASS HID sensor services");
    return 0;
}
