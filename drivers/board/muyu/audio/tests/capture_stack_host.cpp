// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the production capture entrypoints, including the LPASS selectors,
// through simulated, bounded MMIO windows. Never access real audio devices.
#include <cassert>
#include <cstdio>
#include <cstring>
#include "SoundWireModel.h"
#define MUYU_CAPTURE_HOST_TEST 1
#include "capture/SoundWire.cpp"
#include "capture/CaptureHardware.cpp"

namespace {
struct Registers {
    std::vector<uint32_t> values;
    unsigned corrupt = ~0u;
    explicit Registers(unsigned bytes) : values(bytes / 4u) {}
    muyupcm::HostMmioBus io{
        [](void *p, unsigned off) {
            auto &r = *static_cast<Registers *>(p);
            assert(!(off % 4));
            return r.values.at(off / 4) ^ unsigned(off == r.corrupt);
        },
        [](void *p, unsigned off, uint32_t value) {
            assert(!(off % 4));
            static_cast<Registers *>(p)->values.at(off / 4) = value;
        }, this};
};

struct Codec {
    MockSdwState state;
    muyupcm::HostMmioBus io{MockSdwState::rd, MockSdwState::wr, &state};
    explicit Codec(unsigned uid) {
        namespace b = muyu::micboard;
        namespace r = muyucapture::wcd9395_reg;
        state.devId1 = (uint64_t(uid) << 40) | (uint64_t(b::manufacturer) << 24) | (uint64_t(b::part) << 8) | 5;
        state.slaveRegs[r::kDigChipId1] = 5;
        state.slaveRegs[r::kAnaEarStatus] = 0x12;
        state.slaveRegs[r::kDigEfuseVariant] = 0xa;
        state.slaveRegs[r::kDigSwrTxClkRate] = 3;
    }
};
unsigned held = 0, failEnable = 0, failDisable = 0, disables[2]{};
unsigned rail(const char *name) {
    assert(!strcmp(name, "bobb1") || !strcmp(name, "ldob7"));
    return !strcmp(name, "ldob7");
}
} // namespace

extern "C" int muyu_adsp_vrm_enable(const char *name, uint32_t mv) {
    const unsigned i = rail(name), bit = 1u << i;
    assert(!(held & bit) && mv == (i ? 1800u : 0u));
    if (bit == failEnable) return -5;
    held |= bit;
    return 0;
}
extern "C" int muyu_adsp_vrm_disable(const char *name) {
    const unsigned i = rail(name), bit = 1u << i;
    assert(held & bit);
    ++disables[i];
    if (bit == failDisable) {
        failDisable = 0;
        return -16;
    }
    held &= ~bit;
    return 0;
}

int main() {
    using namespace muyucapture;
    namespace b = muyu::micboard;
    IOService owner;
    auto &n = owner.numbers;
    Codec tx(b::tx_uid), rx(b::rx_uid);
    Registers pins(0x20000), va(0x2000), input(0x1000), output(0x1000);
    txBus.master = {&tx.io, b::tx_master};
    rxBus.master = {&rx.io, b::rx_master};
    txMacro = {&input.io, b::tx_macro};
    rxMacro = {&output.io, b::rx_macro};
    vaMacro = {&va.io, b::va_macro};
    lpi = {&pins.io, b::lpi};
    auto idle = [&]() {
        assert(!held && !supplies.held && !online && !clocksOn && !resetReleased && !decimatorsOn);
        assert(!(tx.state.slaveRegs[0x120 + tx.state.activeBank * 16] & 9u));
        assert(!gWcd.anyActive() && !n["CaptureRouteActive"] && !n["CaptureSupplyVotes"]);
        for (const auto &p : b::paths) {
            assert(!(txMacro.read(0x400 + 0x80 * p.dec) & 0x20));
            assert(!(txMacro.read(0x100 + 8 * p.dec) & 15));
        }
        for (const auto &g : kGates) assert((g.region->read(g.offset) & g.mask) == g.before);
        for (const auto &p : gSavedPins) assert(!p.valid);
    };
    setCaptureHardwareEnabled(false);
    assert(captureHardwareOn(&owner) == int(Wcd9395Error::Disabled));
    idle();
    setCaptureHardwareEnabled(true);
    failEnable = 2;
    assert(captureHardwareOn(&owner) == -5 && !held);
    failEnable = 0;
    idle();

    for (unsigned i = 0; i < 60; ++i) {
        auto action = i % 3 == 0 ? captureHardwareOn : i % 3 == 1 ? captureTestAmic1 : captureTestAmic5;
        if (i % 7 == 0) captureHardwareOnDspReconnect(&owner);
        if (i % 3 != 0) {
            // A physical reset can restore a non-zero, unselected input.
            namespace r = wcd9395_reg;
            const auto &p = b::paths[i % 3 == 1 ? 1 : 0];
            tx.state.slaveRegs[r::txAmicMuxReg(p.adc)] |= uint8_t(3u << r::txAmicMuxShift(p.adc));
            tx.state.slaveRegs[r::txAnaModeReg(p.adc)] |= uint8_t(1u << r::txAnaModeShift(p.adc));
            tx.state.slaveRegs[r::anaMicbReg(p.bias)] |= r::kMicbModePullUp;
        }
        assert(!action(&owner) && online && held == 3 && n.at("CaptureRouteActive"));
        assert(dualmic::unusedPathsOff(i % 3 == 0 ? 3u : i % 3 == 1 ? 1u : 2u, txBus));
        assert(n.at("CaptureActiveADCs") == (i % 3 == 0 ? 9u : i % 3 == 1 ? 1u : 8u));
        assert(n.at("CaptureDP1Mask") == 9 && n.at("CaptureActiveDecimators") == 3);
        assert(n.at("CaptureDP1Bank") == tx.state.activeBank);
        for (const auto &p : b::paths) {
            assert((txMacro.read(0x400 + 0x80 * p.dec) & 0x3f) == 0x24);
            assert((txMacro.read(0x100 + 8 * p.dec) & 15) == p.adc);
            assert((txMacro.read(0x40c + 0x80 * p.dec) & 255) == b::decimator_gain_db);
        }
        const auto before0 = disables[0], before1 = disables[1];
        failDisable = i % 4 == 0 ? 1u : 0u;
        assert(!captureHardwareOff(&owner) && !captureHardwareOff(&owner));
        assert(disables[0] == before0 + 1 + unsigned(i % 4 == 0) && disables[1] == before1 + 1);
        idle();
    }
    assert(n.at("CaptureHardwareStarts") == 60 && n.at("CaptureHardwareStops") == 60);
    // A floating input that cannot be disconnected must veto capture, and
    // the teardown must preserve the failing register and its masked value.
    const auto &spare = b::paths[1];
    const unsigned mux = wcd9395_reg::txAmicMuxReg(spare.adc);
    const unsigned sel = 1u << wcd9395_reg::txAmicMuxShift(spare.adc);
    tx.state.slaveRegs[mux] = uint8_t(sel);
    tx.state.ignoreWriteReg = mux;
    assert(captureTestAmic1(&owner) == int(Wcd9395Error::BusIo));
    assert(n.at("CaptureRouteFaultRegister") == mux && n.at("CaptureRouteFaultActual") == sel);
    assert(!n.at("CaptureRouteFaultExpected") && !captureHardwareOff(&owner));
    idle();
    tx.state.ignoreWriteReg = ~0u;
    assert(!captureTestAmic1(&owner) && !captureHardwareOff(&owner));
    idle();
    tx.state.latchFault = 0x128u;
    assert(captureHardwareOn(&owner) == int(Wcd9395Error::PortFailed));
    assert(n.at("CaptureRouteFaultRegister") && !captureHardwareOff(&owner));
    idle();
    input.corrupt = 0x108u; // DEC1 selector cannot be read back.
    assert(captureHardwareOn(&owner) == int(Wcd9395Error::DecimatorFailed));
    input.corrupt = ~0u;
    assert(!captureHardwareOff(&owner));
    idle();
    assert(!captureHardwareOn(&owner) && !captureHardwareOff(&owner));
    idle();
    puts("CaptureHardware: 60 opens, analogue isolation, reconnect, LPASS, DP1 and partial supply release passed");
}
