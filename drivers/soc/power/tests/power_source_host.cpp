// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit test compiling MuyuPowerSource.cpp directly with minimal IOKit stubs
// to verify publishPowerSource() and markStale()/invalidatePowerSource() clear
// Amperage, InstantAmperage, TimeRemaining, AvgTimeToEmpty, and AvgTimeToFull.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

struct OSObject {
    mutable int refs = 1;
    virtual ~OSObject() = default;
    void retain() const { ++refs; }
    void release() const {
        if (--refs == 0) delete this;
    }
};

struct OSSymbol : OSObject {
    std::string s;
    explicit OSSymbol(const char *c) : s(c ? c : "") {}
    static const OSSymbol *withCString(const char *c) { return new OSSymbol(c); }
};

struct OSString : OSObject {
    std::string s;
    explicit OSString(const char *c) : s(c ? c : "") {}
    static OSString *withCString(const char *c) { return new OSString(c); }
};

struct OSBoolean : OSObject {
    bool v;
    explicit OSBoolean(bool b) : v(b) {}
};

static OSBoolean gTrue(true);
static OSBoolean gFalse(false);
#define kOSBooleanTrue (&gTrue)
#define kOSBooleanFalse (&gFalse)

struct OSNumber : OSObject {
    uint64_t v = 0;
    unsigned bits = 32;
    OSNumber(uint64_t val, unsigned b) : v(val), bits(b) {}
    static OSNumber *withNumber(uint64_t val, unsigned b) { return new OSNumber(val, b); }
};

struct OSDictionary : OSObject {
    std::map<std::string, OSObject *> entries;
    ~OSDictionary() override {
        for (auto &kv : entries) kv.second->release();
    }
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary(); }
    void setObject(const char *k, OSObject *o) {
        if (!k || !o) return;
        o->retain();
        auto it = entries.find(k);
        if (it != entries.end()) it->second->release();
        entries[k] = o;
    }
};

struct OSArray : OSObject {
    std::vector<OSObject *> items;
    ~OSArray() override {
        for (auto *p : items) p->release();
    }
    static OSArray *withCapacity(unsigned) { return new OSArray(); }
    void setObject(OSObject *o) {
        if (!o) return;
        o->retain();
        items.push_back(o);
    }
};

#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)
#define OSTypeAlloc(T) (new T())
#define OSDeclareDefaultStructors(T)
#define OSDefineMetaClassAndStructors(T, S)
#define IOLog(...) ((void)0)

struct IOService : OSObject {
    bool init() { return true; }
    bool attach(IOService *) { return true; }
    void registerService() {}
};

struct IOPMrootDomain {
    unsigned emergencies = 0;
    void receivePowerNotification(unsigned event) {
        if (event == 1) ++emergencies;
    }
};

static IOPMrootDomain gRootDomain;
static inline IOPMrootDomain *getPMRootDomain() { return &gRootDomain; }

using clock_sec_t = uint32_t;
using clock_usec_t = uint32_t;
static uint32_t calendarSec = 1700000000u;
static inline void clock_get_calendar_microtime(clock_sec_t *s, clock_usec_t *u) {
    *s = calendarSec;
    *u = 123456u;
}

static constexpr uint32_t kIOPSFamilyCodeDisconnected = 0;
static constexpr uint32_t kIOPSFamilyCodeUSBHost = 1;
static constexpr uint32_t kIOPSFamilyCodeUSBChargingPortDownstream = 2;
static constexpr uint32_t kIOPSFamilyCodeUSBChargingPortDedicated = 3;
static constexpr uint32_t kIOPSFamilyCodeUSBCPD = 4;
static constexpr uint32_t kIOPSFamilyCodeUSBCTypeC = 5;
static constexpr unsigned kIOPMPowerEmergency = 1;
static constexpr const char *kIOPMPSAdapterDetailsKey = "AdapterDetails";
static constexpr const char *kIOPMPSAdapterDetailsFamilyKey = "FamilyCode";
static constexpr const char *kIOPMPSAdapterDetailsVoltage = "Voltage";
static constexpr const char *kIOPMPSAdapterDetailsAmperageKey = "Amperage";
static constexpr const char *kIOPMPSAdapterDetailsWattsKey = "Watts";
static constexpr const char *kIOPMPSAdapterDetailsPMUConfigurationKey = "PMUConfiguration";
static constexpr const char *kIOPMPSAdapterDetailsIDKey = "AdapterID";
static constexpr const char *kIOPMPSAdapterDetailsDescriptionKey = "Description";

struct IOPMPowerSource : IOService {
    std::map<std::string, OSObject *> props;
    bool external = false;
    bool charging = false;
    bool warn = false;
    bool critical = false;
    int amperage = -1;
    int timeRemaining = -1;
    unsigned updates = 0;

    ~IOPMPowerSource() override {
        for (auto &kv : props) kv.second->release();
    }

    void setPSProperty(const OSSymbol *k, OSObject *v) {
        if (!k || !v) return;
        v->retain();
        auto it = props.find(k->s);
        if (it != props.end()) it->second->release();
        props[k->s] = v;
    }
    void setBatteryInstalled(bool) {}
    void setExternalConnected(bool v) { external = v; }
    void setExternalChargeCapable(bool) {}
    void setIsCharging(bool value) { charging = value; }
    void setAtWarnLevel(bool v) { warn = v; }
    void setAtCriticalLevel(bool v) { critical = v; }
    void setCurrentCapacity(unsigned) {}
    void setMaxCapacity(unsigned) {}
    void setVoltage(unsigned) {}
    void setAmperage(int a) { amperage = a; }
    void setCycleCount(unsigned) {}
    void setTimeRemaining(int t) { timeRemaining = t; }
    void updateStatus() { ++updates; }

    uint64_t getNum(const char *k) const {
        auto it = props.find(k);
        assert(it != props.end());
        auto *n = static_cast<OSNumber *>(it->second);
        return n->v;
    }
    bool getBool(const char *k) const {
        auto it = props.find(k);
        assert(it != props.end());
        return static_cast<OSBoolean *>(it->second)->v;
    }
};

// Stub headers matched by MuyuPowerSource.cpp's #includes via -I overrides created in run-host-tests.sh.
#define MUYU_POWER_SOURCE_HOST_STUBS_INCLUDED 1
#include "MuyuPowerSource.cpp"

int main()
{
    IOService owner;
    muyupower::MuyuBatterySnapshot snap{};
    assert(!muyupower::publishPowerSource(&owner, snap, {}) && !gBattery);
    snap.valid = true;
    snap.power.valid = true;
    snap.power.installed = true;
    snap.power.percent = 67;
    snap.power.voltageMv = 4050;
    snap.power.amperageMa = -1450;
    snap.power.toEmpty = 210;
    snap.power.toFull = muyupower::kTimeUnknown;
    snap.power.cycles = 42;
    snap.power.online = false;
    snap.power.charging = false;
    snap.reserve.external = false;
    snap.reserve.remaining = 210;

    assert(muyupower::publishPowerSource(&owner, snap, {}));
    assert(gBattery != nullptr);
    assert(gBattery->props.count("MuyuStandbyGauge") == 0);
    assert(gBattery->getBool("TelemetryValid") == true);
    assert(gBattery->amperage == -1450);
    assert(static_cast<int64_t>(gBattery->getNum("InstantAmperage")) == -1450);
    assert(gBattery->timeRemaining == 210);
    assert(gBattery->getNum("AvgTimeToEmpty") == 210u);
    assert(gBattery->getNum("AvgTimeToFull") == muyupower::kTimeUnknown);

    // A setting change must not advance a gauge sample. Ignore the cycle
    // straddling wake and preserve the first complete pair across later reads.
    {
        auto m = snap;
        using muyupower::GaugePort;
        muyupower::PortHint port{};
        assert(muyupower::gaugePort(port) == GaugePort::Unknown);
        port.known = true;
        assert(muyupower::gaugePort(port) == GaugePort::Detached);
        m.channelUp = true;
        m.layout = PbmLayoutQti;
        m.validMask = pagani_bm_bit(PbmChargeCounter) | pagani_bm_bit(PbmVoltage) |
                      pagani_bm_bit(PbmUsbOnline) | pagani_bm_bit(PbmStatus);
        m.rawVoltUv = 4050123;
        auto sample = [&](uint32_t cycle, int32_t uah, uint32_t t) {
            calendarSec = t;
            m.cyclesDone = cycle;
            m.rawChargeCounter = uah;
            ++m.generation;
            assert(muyupower::publishPowerSource(&owner, m, {false, true, muyupower::gaugePort(port)}));
        };
        auto value = [](const char *key) {
            auto *g = static_cast<OSDictionary *>(gBattery->props.at("MuyuStandbyGauge"));
            return static_cast<OSNumber *>(g->entries.at(key))->v;
        };
        sample(7, 6123456, 1700000000);
        sample(7, 6123000, 1700000002);
        assert(value("NowMs") == 1700000000123ull && value("NowUah") == 6123456);
        assert(value("NowBattery") == 1 && value("NowUv") == 4050123);
        muyupower::wakePowerSource();
        sample(8, 6123456, 1700001802);
        assert(value("Sequence") == 1 && value("EntryCycle") == 7 && !value("ResumeMs"));
        sample(9, 6078123, 1700001807);
        sample(10, 6077102, 1700001812);
        assert(value("ResumeMs") == 1700001807123ull && value("ResumeUah") == 6078123);
        assert(value("ResumeCycle") == 9 && value("EntryUah") == 6123456);
        assert(value("EntryPort") == 1 && value("ResumePort") == 1);
        assert(value("NowUah") == 6077102 && value("NowCycle") == 10);
        muyupower::wakePowerSource();
        m.rawUsbOnline = 1;
        sample(11, 6077102, 1700001822);
        assert(!value("NowBattery") && !value("ResumeMs") && value("Sequence") == 2);
        m.rawUsbOnline = 0;
        m.validMask &= ~pagani_bm_bit(PbmChargeCounter);
        sample(12, 6077102, 1700001827);
        assert(!value("NowUah") && !value("ResumeMs") && !value("ResumeBattery"));
        m.validMask |= pagani_bm_bit(PbmChargeCounter);
        sample(13, 6076000, 1700001832);
        assert(!value("ResumeUah") && value("NowUah") == 6076000);
        muyupower::invalidatePowerSource();
        muyupower::wakePowerSource();
        sample(1, 6073000, 1700001837);
        assert(!value("EntryMs") && !value("ResumeMs"));
        muyupower::wakePowerSource();
        port.connected = true;
        assert(muyupower::gaugePort(port) == GaugePort::Source);
        sample(2, 6066000, 1700001842);
        sample(3, 6061000, 1700001847);
        assert(value("ResumeBattery") == 1 && value("ResumePort") == 3);
        port.sink = true;
        m.rawUsbOnline = 1;
        assert(muyupower::gaugePort(port) == GaugePort::Sink);
        sample(4, 6061000, 1700001852);
        assert(value("NowPort") == 2 && !value("NowBattery") && value("ResumePort") == 3);
    }

    // Charging snapshot populates AvgTimeToFull too.
    snap.power.amperageMa = 2300;
    snap.power.toEmpty = muyupower::kTimeUnknown;
    snap.power.toFull = 55;
    snap.power.charging = true;
    snap.reserve.remaining = 55;
    assert(muyupower::publishPowerSource(&owner, snap, {}));
    assert(gBattery->amperage == 2300);
    assert(static_cast<int64_t>(gBattery->getNum("InstantAmperage")) == 2300);
    assert(gBattery->timeRemaining == 55);
    assert(gBattery->getNum("AvgTimeToFull") == 55u);

    // A partial PMIC cycle after a successful read must not leave a stale
    // positive charge rate or an old SystemLoad marked as current.
    assert(gBattery->charging);
    const unsigned initial = gBattery->updates;
    muyupower::MuyuBatterySnapshot failed{};
    failed.timeouts = 354;
    assert(muyupower::publishPowerSource(&owner, failed, {}));
    assert(!gBattery->getBool("TelemetryValid"));
    assert(!gBattery->charging && !gBattery->amperage);
    assert(gBattery->getNum("InstantAmperage") == 0);
    assert(gBattery->timeRemaining == static_cast<int>(muyupower::kTimeUnknown));
    assert(static_cast<OSDictionary *>(gBattery->props.at("PowerTelemetryData"))->entries.empty());
    assert(muyupower::publishPowerSource(&owner, failed, {}));
    assert(gBattery->updates == initial + 1);
    assert(muyupower::publishPowerSource(&owner, snap, {}));
    assert(gBattery->charging && gBattery->getBool("TelemetryValid") && gBattery->amperage == 2300);
    assert(gBattery->updates == initial + 2);

    const unsigned updatesBefore = gBattery->updates;
    muyupower::invalidatePowerSource();
    assert(gBattery->updates == updatesBefore + 1u);
    assert(gBattery->getBool("TelemetryValid") == false);
    assert(gBattery->amperage == 0);
    assert(static_cast<int64_t>(gBattery->getNum("InstantAmperage")) == 0);
    assert(gBattery->timeRemaining == static_cast<int>(muyupower::kTimeUnknown));
    assert(gBattery->getNum("AvgTimeToEmpty") == muyupower::kTimeUnknown);
    assert(gBattery->getNum("AvgTimeToFull") == muyupower::kTimeUnknown);

    // erhai v1.0.1 1675322: invalidatePowerSource() and wakePowerSource() clear lastCritical_
    // alongside MuyuBattmgrClient::wake() clearing reserveState so negotiating chargers get a
    // fresh 30 s kDrainSettleMs window without immediately tripping kIOPMPowerEmergency.
    muyupower::Reserve reserveState{};
    muyupower::MuyuBatterySnapshot low{};
    low.valid = true;
    low.power.valid = true;
    low.power.installed = true;
    low.power.percent = 2;
    low.power.voltageMv = 3400;
    low.power.amperageMa = -1500;
    low.power.online = true;
    low.power.charging = false;
    low.power.toEmpty = 5;
    low.power.toFull = muyupower::kTimeUnknown;

    auto publishAt = [&](uint64_t nowMs) {
        low.reserve = muyupower::reserve(reserveState, low.power, nowMs);
        assert(muyupower::publishPowerSource(&owner, low, {true}));
    };

    const unsigned emergBefore = gRootDomain.emergencies;
    publishAt(110000ULL);
    assert(gBattery->external && !gBattery->critical && gRootDomain.emergencies == emergBefore);
    publishAt(140000ULL);
    assert(!gBattery->external && gBattery->critical && gRootDomain.emergencies == emergBefore + 1u);

    // Invalidate resets both reserveState and lastCritical_ -> fresh 30 s window.
    reserveState.reset();
    muyupower::invalidatePowerSource();
    publishAt(140100ULL);
    assert(gBattery->external && !gBattery->critical && gRootDomain.emergencies == emergBefore + 1u);
    publishAt(170099ULL);
    assert(gBattery->external && !gBattery->critical && gRootDomain.emergencies == emergBefore + 1u);
    publishAt(170100ULL);
    assert(!gBattery->external && gBattery->critical && gRootDomain.emergencies == emergBefore + 2u);

    // s2idle wake resets both reserveState and lastCritical_ -> fresh 30 s window when online,
    // while offline <= 2% stays immediately critical.
    reserveState.reset();
    muyupower::wakePowerSource();
    publishAt(170200ULL);
    assert(gBattery->external && !gBattery->critical && gRootDomain.emergencies == emergBefore + 2u);
    publishAt(200199ULL);
    assert(gBattery->external && !gBattery->critical && gRootDomain.emergencies == emergBefore + 2u);
    publishAt(200200ULL);
    assert(!gBattery->external && gBattery->critical && gRootDomain.emergencies == emergBefore + 3u);

    reserveState.reset();
    muyupower::wakePowerSource();
    low.power.online = false;
    publishAt(200300ULL);
    assert(!gBattery->external && gBattery->critical && gRootDomain.emergencies == emergBefore + 4u);

    // A missing sample does not re-arm an already reported critical condition.
    assert(muyupower::publishPowerSource(&owner, failed, {}));
    assert(!gBattery->getBool("TelemetryValid") && gBattery->critical);
    publishAt(200400ULL);
    assert(gRootDomain.emergencies == emergBefore + 4u);
    delete gBattery;
    gBattery = nullptr;
    std::puts("power_source_host: PASS");
    return 0;
}
