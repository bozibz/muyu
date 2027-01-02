// SPDX-License-Identifier: BSD-2-Clause-Patent
#ifndef _IOKIT_HID_IOHIDEVENT_H
#define _IOKIT_HID_IOHIDEVENT_H

#include <IOKit/IOTypes.h>
#include <libkern/c++/OSObject.h>

typedef uint32_t IOHIDEventType;
typedef uint32_t IOHIDBiometricEventType;
typedef uint32_t IOHIDPowerType;
typedef uint32_t IOHIDPowerSubType;

enum {
    kIOHIDEventTypeAmbientLightSensor = 12,
    kIOHIDEventTypeTemperature = 15,
    kIOHIDEventTypePower = 25,
};

enum {
    kIOHIDEventColorSpaceXYZ = 1,
    kIOHIDEventFieldAmbientLightSensorColorTemperature = kIOHIDEventTypeAmbientLightSensor << 16 | 10,
    kIOHIDEventFieldAmbientLightSensorIlluminance = kIOHIDEventTypeAmbientLightSensor << 16 | 11,
};

class IOHIDEvent : public OSObject {
    OSDeclareDefaultStructors(IOHIDEvent)
public:
    static IOHIDEvent *ambientLightSensorEvent(
        AbsoluteTime timeStamp,
        UInt32 level,
        UInt8 colorSpace,
        double colorComponent0,
        double colorComponent1,
        double colorComponent2,
        IOOptionBits options = 0);
    void setDoubleValue(uint32_t field, double value, IOOptionBits options = 0);

    static IOHIDEvent *ambientLightSensorEvent(
        AbsoluteTime timeStamp,
        UInt32 level,
        UInt32 ch0 = 0,
        UInt32 ch1 = 0,
        UInt32 ch2 = 0,
        UInt32 ch3 = 0,
        IOOptionBits options = 0);

    static IOHIDEvent *temperatureEvent(
        AbsoluteTime timeStamp,
        IOFixed temperature,
        IOOptionBits options = 0);
    static IOHIDEvent *powerEvent(
        AbsoluteTime timeStamp,
        int64_t measurement,
        IOHIDPowerType powerType,
        IOHIDPowerSubType powerSubType = 0,
        IOOptionBits options = 0);
    static IOHIDEvent *vendorDefinedEvent(
        AbsoluteTime timeStamp,
        UInt32 usagePage,
        UInt32 usage,
        UInt32 version,
        UInt8 *data,
        UInt32 length,
        IOOptionBits options = 0);
};

#endif /* _IOKIT_HID_IOHIDEVENT_H */
