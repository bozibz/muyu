// SPDX-License-Identifier: BSD-2-Clause-Patent
// Clean-room IOHIDEventService sensor wrapper over registry properties published by a provider.
#pragma once

#ifndef MUYU_HID_HOST_TEST
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <IOKit/hid/IOHIDEvent.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
#include <IOKit/hidevent/IOHIDEventService.h>
#pragma clang diagnostic pop
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#endif

namespace muyu_hid {

// Usage page/usage matching AppleARMPMUTempSensor and AppleARMPMUPowerSensor; powerType values
// match IOHIDEventTypes.h (1 = current, 2 = voltage).
// Mac sensor compatibility mapping on SM8635 (muyu): 待对照 muyu 实时 FDT/厂商模块核实.
struct Quantity {
    uint32_t page;
    uint32_t usage;
    uint32_t event;
    uint32_t powerType;
};

inline constexpr Quantity kTemperature{0xff00u, 5u, kIOHIDEventTypeTemperature, 0u};
inline constexpr Quantity kCurrent{0xff08u, 2u, kIOHIDEventTypePower, 1u};
inline constexpr Quantity kVoltage{0xff08u, 3u, kIOHIDEventTypePower, 2u};

struct Sensor {
    const char *product;
    const char *key;
    Quantity quantity;
    int32_t perUnit;  // raw property counts per 1 degC, 1 A, or 1 V
};

inline IOFixed toFixed16_16(int32_t raw, int32_t perUnit)
{
    if (perUnit <= 0) return 0;
    const int64_t denom = int64_t(perUnit);
    const int64_t half = raw < 0 ? -denom / 2 : denom / 2;
    return IOFixed((int64_t(raw) * 65536 + half) / denom);
}

// Returns nullptr whenever the backing property is absent so stale readings are never repeated.
inline IOHIDEvent *copyReading(IOService *source, const Sensor &sensor)
{
    if (!source) return nullptr;
    OSObject *property = source->copyProperty(sensor.key);
    OSNumber *number = OSDynamicCast(OSNumber, property);
    IOHIDEvent *event = nullptr;
    if (number) {
        const IOFixed value = toFixed16_16(int32_t(number->unsigned32BitValue()), sensor.perUnit);
        const uint64_t now = mach_absolute_time();
        event = sensor.quantity.event == kIOHIDEventTypeTemperature
                    ? IOHIDEvent::temperatureEvent(now, value)
                    : IOHIDEvent::powerEvent(now, value, sensor.quantity.powerType);
    }
    OSSafeReleaseNULL(property);
    return event;
}

template <class Service, unsigned N>
void publish(IOService *owner, const Sensor (&sensors)[N])
{
    if (!owner) return;
    for (const Sensor &sensor : sensors) {
        Service *service = OSTypeAlloc(Service);
        bool ok = service && service->configure(sensor) && service->attach(owner);
        if (ok && !service->start(owner)) {
            // IOHIDEventService::start() allocates an internal timer that free() does not release.
            service->stop(owner);
            service->detach(owner);
            ok = false;
        }
        if (!ok) IOLog("%s: no HID sensor %s\n", owner->getName(), sensor.product);
        OSSafeReleaseNULL(service);  // registry holds a reference for attached services
    }
}

}  // namespace muyu_hid

// Each kext must declare a distinct OSMetaClass name because OSMetaClass names are global.
#define MUYU_HID_SENSOR_SERVICE(Service)                                                                        \
    class Service : public IOHIDEventService {                                                                  \
        OSDeclareDefaultStructors(Service)                                                                      \
        const muyu_hid::Sensor *sensor = nullptr;                                                               \
                                                                                                                \
    protected:                                                                                                  \
        OSString *getProduct() override { return OSDynamicCast(OSString, getProperty("Product")); }             \
        UInt32 getPrimaryUsagePage() override { return sensor ? sensor->quantity.page : 0u; }                   \
        UInt32 getPrimaryUsage() override { return sensor ? sensor->quantity.usage : 0u; }                      \
        IOHIDEvent *copyMatchingEvent(OSDictionary *) override {                                                \
            return sensor ? muyu_hid::copyReading(getProvider(), *sensor) : nullptr;                            \
        }                                                                                                       \
                                                                                                                \
    public:                                                                                                     \
        bool configure(const muyu_hid::Sensor &which) {                                                         \
            sensor = &which;                                                                                    \
            return init() && setProperty("Product", which.product) &&                                           \
                   setProperty("Built-In", kOSBooleanTrue) && setProperty("HIDServiceSupport", kOSBooleanTrue); \
        }                                                                                                       \
        IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *, IOOptionBits) override {                       \
            return (sensor && type == sensor->quantity.event) ? copyMatchingEvent(nullptr) : nullptr;           \
        }                                                                                                       \
    };                                                                                                          \
    _Pragma("clang diagnostic push")                                                                            \
    _Pragma("clang diagnostic ignored \"-Wunused-variable\"")                                                   \
    OSDefineMetaClassAndStructors(Service, IOHIDEventService)                                                   \
    _Pragma("clang diagnostic pop")
