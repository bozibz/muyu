// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host unit tests for MuyuThermalPressure.h (AppleSMCSensorDispatcher / mTPL + IOPM).
#include <cstdio>
#include <cstring>
#include "../MuyuThermalPressure.h"

using namespace muyu_thermal::pressure;

namespace {

int failures = 0;

#define CHECK(expr)                                                                 \
    do {                                                                            \
        if (!(expr)) {                                                              \
            std::printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);             \
            ++failures;                                                             \
        }                                                                           \
    } while (0)

void testWireFormat()
{
    uint32_t keys[kSlots];
    uint32_t vals[kSlots];
    fillKeys(keys);
    CHECK(keys[0] == kKeyMtpl && kKeyMtpl == 0x6d54504cu);
    for (uint32_t i = 1; i < kSlots; ++i) CHECK(keys[i] == 0u);

    fillValues(vals, kHeavy);
    CHECK(vals[0] == kHeavy);
    for (uint32_t i = 1; i < kSlots; ++i) CHECK(vals[i] == 0u);

    CHECK(kArrayBytes == 60u && kWriteBytes == 88u && kKeyCount == 1u);
    CHECK(std::strcmp(kEntitlement, "com.apple.private.smcsensor.user-access") == 0);
}

void testLevelMappingAndIopmValues()
{
    CHECK(levelFromThermal(0, 0, false, false) == kNominal);
    CHECK(levelFromThermal(0, 1, false, false) == kNominal);
    CHECK(levelFromThermal(0, 2, false, false) == kModerate);
    CHECK(levelFromThermal(1, 0, false, false) == kModerate);
    CHECK(levelFromThermal(2, 0, false, false) == kHeavy);
    // Single-sample emergency or missingHot stays Trapping (never jumps straight to Sleeping).
    CHECK(levelFromThermal(3, 0, false, false) == kTrapping);
    CHECK(levelFromThermal(0, 0, true, false) == kTrapping);
    CHECK(levelFromThermal(0, 0, false, true) == kSleeping);

    CHECK(iopmWarningValue(kNominal) == kIopmNormal);
    CHECK(iopmWarningValue(kModerate) == kIopmNormal);
    CHECK(iopmWarningValue(kHeavy) == kIopmNormal);
    CHECK(iopmWarningValue(kTrapping) == kIopmWarning);
    CHECK(iopmWarningValue(kSleeping) == kIopmTrap);
    CHECK(std::strcmp(levelName(kSleeping), "sleeping") == 0);
    CHECK(std::strcmp(levelName(99), "?") == 0);
}

void testCritOverTempGuard()
{
    CritOverTempGuard g;
    CHECK(!g.step(1079, 400, 1000));
    // First sample at 108.0 C starts hold timer.
    CHECK(!g.step(1080, 400, 2000));
    CHECK(g.critActive && !g.sleeping);
    // Before 3000 ms elapsed: still not sleeping.
    CHECK(!g.step(1090, 400, 4999));
    // At 3000 ms sustained: enters sleeping.
    CHECK(g.step(1090, 400, 5000));
    // Drop to 105.0 C: still in hysteresis band.
    CHECK(g.step(1050, 400, 6000));
    // Drop below 105.0 C with safe battery: clears sleeping.
    CHECK(!g.step(1049, 400, 7000));

    // Battery critical >= 52.0 C for 3000 ms triggers sleeping independently.
    CHECK(!g.step(700, 520, 10000));
    CHECK(!g.step(700, 520, 12999));
    CHECK(g.step(700, 520, 13000));
    // Both missing while sleeping must not spuriously clear.
    CHECK(g.step(kInvalidDeci, kInvalidDeci, 14000));
    // Battery still >= 50.0 C keeps sleeping.
    CHECK(g.step(700, 500, 15000));
    CHECK(!g.step(700, 499, 16000));

    // Brief spike below 3 s resets cleanly.
    CHECK(!g.step(1100, 400, 20000));
    CHECK(!g.step(900, 400, 21000));
    CHECK(!g.critActive && !g.sleeping);
}

void testIopmWarningGate()
{
    IopmWarningGate gate;
    auto d = gate.step(kNominal, 0);
    CHECK(d.emitWarning && d.warningValue == 0u && !d.emitOverTemp);
    // Repeat Nominal is quiet.
    d = gate.step(kNominal, 1000);
    CHECK(!d.emitWarning && !d.emitOverTemp);
    // Moderate/Heavy stay at Normal (0) so ThermalTrap popup stays quiet.
    d = gate.step(kModerate, 2000);
    CHECK(!d.emitWarning && !d.emitOverTemp);
    d = gate.step(kHeavy, 3000);
    CHECK(!d.emitWarning && !d.emitOverTemp);

    // Trapping escalates immediately to kIopmWarning (100).
    d = gate.step(kTrapping, 4000);
    CHECK(d.emitWarning && d.warningValue == kIopmWarning && !d.emitOverTemp);

    // Sleeping escalates to kIopmTrap (110) and fires kIOPMOverTemp exactly once.
    d = gate.step(kSleeping, 5000);
    CHECK(d.emitWarning && d.warningValue == kIopmTrap && d.emitOverTemp);
    d = gate.step(kSleeping, 6000);
    CHECK(!d.emitWarning && !d.emitOverTemp);

    // Cooling holds warning for 10 s before clearing to 0.
    d = gate.step(kNominal, 7000);
    CHECK(!d.emitWarning && !d.emitOverTemp);
    d = gate.step(kNominal, 16999);
    CHECK(!d.emitWarning);
    d = gate.step(kNominal, 17000);
    CHECK(d.emitWarning && d.warningValue == 0u);

    // Rollback restores previous notified value.
    gate.rollbackWarning(static_cast<int32_t>(kIopmWarning));
    CHECK(gate.notifiedVal == static_cast<int32_t>(kIopmWarning));
}

void testDispatcherUse()
{
    DispatcherUse u;
    for (int i = 1; i <= 5; ++i) u.recordRead(i * 10);
    CHECK(u.client[0].pid == 10 && u.client[3].pid == 40 && u.otherReads == 1u);
    u.recordRead(20);
    CHECK(u.client[1].reads == 2u && u.otherReads == 1u);

    uint8_t req[kWriteBytes]{};
    // Short buffer rejected.
    CHECK(!u.recordWrite(req, kWriteBytes - 1u));
    CHECK(u.badWrites == 1u);
    // Too many pairs (>5) rejected.
    req[0] = 6u;
    CHECK(!u.recordWrite(req, kWriteBytes));
    CHECK(u.badWrites == 2u);
    // Valid 2-pair write records keys cleanly.
    req[0] = 2u;
    req[8] = 'A'; req[9] = 'B'; req[10] = 'C'; req[11] = 'D';
    req[24] = 'W'; req[25] = 'X'; req[26] = 'Y'; req[27] = 'Z';
    CHECK(u.recordWrite(req, kWriteBytes));
    CHECK(u.writeKeys == 2u && u.written[0] != 0u && u.written[1] != 0u);
    // Duplicate key does not push another entry.
    req[0] = 1u;
    CHECK(u.recordWrite(req, kWriteBytes));
    CHECK(u.writeKeys == 3u && u.written[2] == 0u);
}

void testBgOffPrimePolicy()
{
    BgOffPrimePolicy pol;
    bool inherit = true;
    // Default opt-in disabled (0) leaves XNU scheduler untouched (no call issued).
    CHECK(!pol.evaluate(0, &inherit));
    CHECK(pol.applied == 0);
    // Repeated 0 stays quiet.
    CHECK(!pol.evaluate(0, &inherit));
    // Opt-in 1 issues UTILITY/BACKGROUND inherit=false (off Prime-X4).
    CHECK(pol.evaluate(1, &inherit) && !inherit);
    CHECK(pol.applied == 1);
    // Idempotent repeat 1 (or any non-zero) does not re-issue.
    CHECK(!pol.evaluate(1, &inherit));
    CHECK(!pol.evaluate(7, &inherit));
    // Disabling restores inherit=true.
    CHECK(pol.evaluate(0, &inherit) && inherit);
    CHECK(pol.applied == 0);
    // Re-enabling issues inherit=false again.
    CHECK(pol.evaluate(1, &inherit) && !inherit);

    // Boot-time opt-in (1 directly from unapplied state) issues inherit=false immediately.
    pol.reset();
    CHECK(pol.evaluate(1, &inherit) && !inherit);
}

void testIopmDualPublishGates()
{
    // Non-trapping passive warning levels (0/5/10).
    CHECK(iopmPassiveWarningLevel(0u) == 0u);
    CHECK(iopmPassiveWarningLevel(1u) == 5u);
    CHECK(iopmPassiveWarningLevel(2u) == 5u);
    CHECK(iopmPassiveWarningLevel(3u) == 10u);

    IopmPassiveWarningGate pgate;
    uint32_t w = 99u;
    CHECK(pgate.shouldEmit(0u, &w) && w == 0u);
    // Failed publish does not commit -> still emits.
    CHECK(pgate.shouldEmit(0u, &w) && w == 0u);
    pgate.commit(w);
    CHECK(!pgate.shouldEmit(0u, &w));
    // Fair -> 5 emits, Serious -> 5 stays deduplicated, Critical -> 10 emits.
    CHECK(pgate.shouldEmit(1u, &w) && w == 5u);
    pgate.commit(w);
    CHECK(!pgate.shouldEmit(2u, &w));
    CHECK(pgate.shouldEmit(3u, &w) && w == 10u);
    pgate.commit(w);
    CHECK(!pgate.shouldEmit(3u, &w));

    // CPU speed limit percent calculation.
    CHECK(cpuSpeedLimitPercent(3000000u, 3000000u) == 100u);
    CHECK(cpuSpeedLimitPercent(3200000u, 3000000u) == 100u);
    CHECK(cpuSpeedLimitPercent(1500000u, 3000000u) == 50u);
    CHECK(cpuSpeedLimitPercent(1000u, 3000000u) == 1u);
    CHECK(cpuSpeedLimitPercent(1000000u, 0u) == 100u);

    const uint32_t unc[3] = {0u, 0u, 0u};
    const uint32_t capped[3] = {100u, 75u, 60u};
    CHECK(domainSpeedLimitFromPct(unc, false, false) == 100u);
    CHECK(domainSpeedLimitFromPct(capped, false, false) == 60u);
    CHECK(domainSpeedLimitFromPct(unc, true, false) == 15u);
    CHECK(domainSpeedLimitFromPct(capped, false, true) == 15u);

    // CPU_Power_Limits transition gate.
    IopmCpuLimitsGate lgate;
    CHECK(lgate.shouldEmit(100u, 8u, 0u));
    // Uncommitted publish retries.
    CHECK(lgate.shouldEmit(100u, 8u, 0u));
    lgate.commit(100u, 8u, 0u);
    CHECK(!lgate.shouldEmit(100u, 8u, 0u));
    // Speed drop emits.
    CHECK(lgate.shouldEmit(75u, 8u, 0u));
    lgate.commit(75u, 8u, 0u);
    CHECK(!lgate.shouldEmit(75u, 8u, 0u));
    // Thermal state change emits even at same speed.
    CHECK(lgate.shouldEmit(75u, 8u, 1u));
    lgate.commit(75u, 8u, 1u);
    // Online CPU count change emits.
    CHECK(lgate.shouldEmit(75u, 7u, 1u));
    lgate.commit(75u, 7u, 1u);
    CHECK(!lgate.shouldEmit(75u, 7u, 1u));
}

}  // namespace

int main()
{
    testWireFormat();
    testLevelMappingAndIopmValues();
    testCritOverTempGuard();
    testIopmWarningGate();
    testDispatcherUse();
    testBgOffPrimePolicy();
    testIopmDualPublishGates();
    if (failures) {
        std::printf("muyu_thermal_pressure_host: %d FAILURE(S)\n", failures);
        return 1;
    }
    std::printf("muyu_thermal_pressure_host: ALL PASSED\n");
    return 0;
}
