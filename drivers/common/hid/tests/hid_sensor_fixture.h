// SPDX-License-Identifier: BSD-2-Clause-Patent
// Minimal host fixture covering the IOKit and IOHIDFamily surface used by MuyuHidSensor.h.
#pragma once

#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <map>
#include <string>
#include <vector>

using UInt8 = uint8_t;
using UInt32 = uint32_t;
using IOFixed = int32_t;
using AbsoluteTime = uint64_t;
using IOOptionBits = uint32_t;

namespace host {
inline int objects = 0;
inline int startFailAt = 0;
inline int starts = 0;
inline int attachFailAt = 0;
inline int attaches = 0;
}  // namespace host

class OSObject {
    int refs = 1;

public:
    OSObject() { ++host::objects; }
    virtual ~OSObject() { --host::objects; }
    void retain() { ++refs; }
    void release() {
        assert(refs > 0);
        if (--refs == 0) delete this;
    }
};

#define OSDeclareDefaultStructors(name) public: name() = default; private:
#define OSDefineMetaClassAndStructors(name, base)
#define OSDynamicCast(type, value) dynamic_cast<type *>(value)
#define OSSafeReleaseNULL(value) do { if (value) (value)->release(); (value) = nullptr; } while (0)
#define OSTypeAlloc(type) (new type())

class OSBoolean : public OSObject {};
inline OSBoolean booleanTrue;
inline OSBoolean *const kOSBooleanTrue = &booleanTrue;

class OSNumber : public OSObject {
    uint64_t value;

public:
    explicit OSNumber(uint64_t v) : value(v) {}
    uint32_t unsigned32BitValue() const { return uint32_t(value); }
};

class OSString : public OSObject {
    std::string value;

public:
    explicit OSString(const char *v) : value(v) {}
    const char *getCStringNoCopy() const { return value.c_str(); }
};

class OSDictionary : public OSObject {};

class IOService : public OSObject {
    IOService *provider = nullptr;
    std::map<std::string, OSObject *> properties;

public:
    std::vector<IOService *> clients;  // registry holds a reference to each attached client

    ~IOService() override {
        while (!clients.empty()) {
            clients.back()->stop(this);
            clients.back()->detach(this);
        }
        for (auto &p : properties) p.second->release();
    }
    virtual bool init() { return true; }
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    bool attach(IOService *to) {
        if (++host::attaches == host::attachFailAt) return false;
        retain();
        to->clients.push_back(this);
        provider = to;
        return true;
    }
    void detach(IOService *from) {
        assert(provider == from && from->clients.back() == this);
        from->clients.pop_back();
        provider = nullptr;
        release();
    }
    IOService *getProvider() const { return provider; }
    const char *getName() const { return "host"; }
    OSObject *getProperty(const char *key) const {
        const auto it = properties.find(key);
        return it == properties.end() ? nullptr : it->second;
    }
    OSObject *copyProperty(const char *key) const {
        OSObject *value = getProperty(key);
        if (value) value->retain();
        return value;
    }
    bool setProperty(const char *key, OSObject *value) {
        value->retain();
        removeProperty(key);
        properties[key] = value;
        return true;
    }
    bool setProperty(const char *key, const char *text) {
        OSString *value = new OSString(text);
        setProperty(key, value);
        value->release();
        return true;
    }
    void removeProperty(const char *key) {
        const auto it = properties.find(key);
        if (it == properties.end()) return;
        it->second->release();
        properties.erase(it);
    }
};

#ifdef MUYU_HID_HOST_TEST
using IOHIDEventType = uint32_t;
using IOHIDPowerType = uint32_t;
using IOHIDPowerSubType = uint32_t;

enum {
    kIOHIDEventTypeAmbientLightSensor = 12,
    kIOHIDEventTypeTemperature = 15,
    kIOHIDEventTypePower = 25,
};

class IOHIDEvent : public OSObject {
public:
    static IOHIDEvent *temperatureEvent(AbsoluteTime, IOFixed, IOOptionBits = 0);
    static IOHIDEvent *powerEvent(AbsoluteTime, int64_t, IOHIDPowerType, IOHIDPowerSubType = 0, IOOptionBits = 0);
};
#else
#include <IOKit/hid/IOHIDEvent.h>
#endif

class IOHIDEventService : public IOService {
    bool timer = false;

public:
    ~IOHIDEventService() override { assert(!timer); }
    bool start(IOService *) override {
        timer = true;
        return ++host::starts != host::startFailAt;
    }
    void stop(IOService *) override { timer = false; }
    virtual OSString *getProduct() { return nullptr; }
    virtual UInt32 getPrimaryUsagePage() { return 0; }
    virtual UInt32 getPrimaryUsage() { return 0; }
    virtual IOHIDEvent *copyEvent(IOHIDEventType, IOHIDEvent *, IOOptionBits) { return nullptr; }
    virtual IOHIDEvent *copyMatchingEvent(OSDictionary *) { return nullptr; }
};

inline uint64_t mach_absolute_time() { return 1; }
inline void IOLog(const char *, ...) {}
