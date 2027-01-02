// SPDX-License-Identifier: BSD-2-Clause-Patent
// Full ASan + UBSan host unit tests for real AppleSMC / AppleSMCClient wire ABI,
// finite key enumeration (#KEY / B0AV / CHCE / BSEC / CHLS / MSHP, cmd 8 -> 0xb8),
// privilege-checked CHLS writes, 0x50/0xa8 struct handling, and MuyuChargePolicy hooks.
#include <cstdio>
#include <cstring>
#include <initializer_list>

#include "../SmcStandIn.h"

using namespace muyu_smc;

namespace {

int gFailures = 0;

#define CHECK(expr)                                                               \
    do {                                                                          \
        if (!(expr)) {                                                            \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #expr);  \
            ++gFailures;                                                          \
        }                                                                         \
    } while (0)

template <size_t N>
SmcEndpointResult callKey(const SmcKeyData &in, const SmcRuntimeState &st,
                          const SmcClientAccess &acc, uint8_t (&outBuf)[N])
{
    uint8_t inBuf[N]{};
    std::memcpy(inBuf, &in, sizeof(in));
    std::memset(outBuf, 0xaa, sizeof(outBuf));
    SmcEndpointArgs args{};
    args.selector = kSmcSelCall;
    args.input = inBuf;
    args.inputSize = static_cast<uint32_t>(N);
    args.output = outBuf;
    args.outputSize = static_cast<uint32_t>(N);
    args.active = true;
    return smcEndpointCall(args, st, acc);
}

void testOpenAndWritePrivileges()
{
    const SmcClientAccess none{false, false, false};
    const SmcClientAccess perfPower{true, false, false};   // libSMC / PerfPowerServices
    const SmcClientAccess powerd{true, true, false};       // powerd entitlements
    const SmcClientAccess rootCli{false, false, true};     // root admin

    // Client type gating: 0 (libSMC) and 1 (powerd) allowed, all others unsupported.
    CHECK(smcOpenStatus(kSmcClientTypeLibSmc, perfPower) == SmcOpenStatus::Allowed);
    CHECK(smcOpenStatus(kSmcClientTypePowerd, powerd) == SmcOpenStatus::Allowed);
    CHECK(smcOpenStatus(kSmcClientTypeLibSmc, rootCli) == SmcOpenStatus::Allowed);
    CHECK(smcOpenStatus(kSmcClientTypePowerd, rootCli) == SmcOpenStatus::Allowed);
    CHECK(smcOpenStatus(kSmcClientTypeLibSmc, none) == SmcOpenStatus::NotPrivileged);
    CHECK(smcOpenStatus(kSmcClientTypePowerd, none) == SmcOpenStatus::NotPrivileged);
    CHECK(smcOpenStatus(2u, rootCli) == SmcOpenStatus::Unsupported);
    CHECK(smcOpenStatus(0xffffffffu, powerd) == SmcOpenStatus::Unsupported);

    // CHLS write privilege requires (smc + soc-limit) OR admin.
    CHECK(!smcCanWriteChls(none));
    CHECK(!smcCanWriteChls(perfPower));
    CHECK(smcCanWriteChls(powerd));
    CHECK(smcCanWriteChls(rootCli));
}

void testFiniteKeyEnumerationAndKeyCount()
{
    const SmcClientAccess perfPower{true, false, false};
    SmcRuntimeState st{};
    st.mshpEnabled = true;

    // Read #KEY (big-endian ui32) over 0xa8 (libSMC v2) struct.
    SmcKeyData in{};
    in.key = kSmcKeyCount;
    in.data8 = kSmcCmdReadKeyInfo;
    uint8_t out168[kSmcKeyDataV2Bytes]{};
    auto r = callKey(in, st, perfPower, out168);
    CHECK(r.status == SmcCallStatus::Ok && r.knownKey && r.outputSize == kSmcKeyDataV2Bytes);
    CHECK(r.out.result == kSmcResultOk && r.out.dataSize == 4u && r.out.dataType == kSmcTypeUi32);
    // Tail bytes beyond sizeof(SmcKeyData) must be zeroed.
    for (size_t i = sizeof(SmcKeyData); i < sizeof(out168); ++i) CHECK(out168[i] == 0u);

    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 4u;
    r = callKey(in, st, perfPower, out168);
    CHECK(r.status == SmcCallStatus::Ok && r.out.result == kSmcResultOk);
    const uint32_t keyCount = (uint32_t(r.out.bytes[0]) << 24) |
                              (uint32_t(r.out.bytes[1]) << 16) |
                              (uint32_t(r.out.bytes[2]) << 8) |
                              uint32_t(r.out.bytes[3]);
    CHECK(keyCount == 6u);

    // Enumerate cmd 8 (GET_KEY_FROM_INDEX) from 0..keyCount and verify exact 0xb8 termination
    // (fixes PerfPowerServices PLSMCMetricsAgent::getAllKeys 100% CPU spin).
    const uint32_t expected[6] = {
        kSmcKeyCount, kSmcKeyB0av, kSmcKeyChce, kSmcKeyBsec, kSmcKeyChls, kSmcKeyMshp
    };
    for (uint32_t idx = 0; idx < keyCount; ++idx) {
        SmcKeyData ein{};
        ein.key = 0xdeadbeefu;  // cmd 8 must ignore in.key and use data32!
        ein.data8 = kSmcCmdGetKeyFromIndex;
        ein.data32 = idx;
        auto er = callKey(ein, st, perfPower, out168);
        CHECK(er.status == SmcCallStatus::Ok && er.isKeyEnum && er.knownKey);
        CHECK(er.out.result == kSmcResultOk && er.out.key == expected[idx]);
    }
    // Index == keyCount and large index both return 0xb8 (kSmcResultKeyIndexOutOfBounds).
    for (uint32_t oob : {keyCount, keyCount + 1u, 1024u, 0xffffffffu}) {
        SmcKeyData ein{};
        ein.data8 = kSmcCmdGetKeyFromIndex;
        ein.data32 = oob;
        auto er = callKey(ein, st, perfPower, out168);
        CHECK(er.status == SmcCallStatus::Ok && er.isKeyEnum && !er.knownKey);
        CHECK(er.out.result == kSmcResultKeyIndexOutOfBounds && er.out.key == 0u);
    }

    // With MSHP disabled: #KEY == 5 and index 5 terminates with 0xb8, MSHP read returns 0x84.
    st.mshpEnabled = false;
    in.key = kSmcKeyCount;
    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 4u;
    r = callKey(in, st, perfPower, out168);
    CHECK(r.status == SmcCallStatus::Ok && r.out.bytes[3] == 5u);
    SmcKeyData ein{};
    ein.data8 = kSmcCmdGetKeyFromIndex;
    ein.data32 = 5u;
    r = callKey(ein, st, perfPower, out168);
    CHECK(r.status == SmcCallStatus::Ok && r.out.result == kSmcResultKeyIndexOutOfBounds);

    SmcKeyData min{};
    min.key = kSmcKeyMshp;
    min.data8 = kSmcCmdReadBytes;
    r = callKey(min, st, perfPower, out168);
    CHECK(r.status == SmcCallStatus::Ok && !r.knownKey && r.out.result == kSmcResultNotFound);
}

void testMshpBsecGaugeKeys()
{
    const SmcClientAccess powerd{true, true, false};
    SmcRuntimeState st{};
    st.mshpEnabled = true;
    uint8_t out80[kSmcKeyDataBytes]{};

    // MSHP=1 over 0x50 (powerd v1) struct.
    SmcKeyData in{};
    in.key = kSmcKeyMshp;
    in.data8 = kSmcCmdReadKeyInfo;
    auto r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.result == kSmcResultOk);
    CHECK(r.out.dataType == kSmcTypeUi8 && r.out.dataSize == 1u && r.out.dataAttributes == kSmcAttrRead);
    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 1u;
    r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.result == kSmcResultOk && r.out.bytes[0] == 1u);
    // MSHP is read-only.
    in.data8 = kSmcCmdWriteBytes;
    r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::NotWritable);

    // BSEC = 1, read-only.
    in = {};
    in.key = kSmcKeyBsec;
    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 1u;
    r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.bytes[0] == 1u);
    in.data8 = kSmcCmdWriteBytes;
    r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::NotWritable);

    // B0AV and CHCE before gauge is valid -> NotReady.
    st.gaugeValid = false;
    in = {};
    in.key = kSmcKeyB0av;
    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 2u;
    CHECK(callKey(in, st, powerd, out80).status == SmcCallStatus::NotReady);
    in.key = kSmcKeyChce;
    in.dataSize = 1u;
    CHECK(callKey(in, st, powerd, out80).status == SmcCallStatus::NotReady);

    // Populate live gauge snapshot: 4185 mV (0x1059), external charger connected.
    const uint32_t packed = packSmcGaugeSnapshot(true, true, 4185);
    const SmcGaugeSnapshot snap = unpackSmcGaugeSnapshot(packed);
    CHECK(snap.valid && snap.externalCharger && snap.voltageMv == 4185u);
    st.gaugeValid = snap.valid;
    st.externalCharger = snap.externalCharger;
    st.voltageMv = snap.voltageMv;

    in = {};
    in.key = kSmcKeyB0av;
    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 2u;
    r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.result == kSmcResultOk);
    CHECK(r.out.bytes[0] == 0x59u && r.out.bytes[1] == 0x10u);

    in = {};
    in.key = kSmcKeyChce;
    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 1u;
    r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.result == kSmcResultOk && r.out.bytes[0] == 1u);

    // Valid snapshot with 0 mV (battery absent) returns kSmcResultNotFound cleanly.
    st.voltageMv = 0u;
    in = {};
    in.key = kSmcKeyB0av;
    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 2u;
    r = callKey(in, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.result == kSmcResultNotFound);

    // Wrong read size rejected cleanly.
    in.dataSize = 4u;
    CHECK(callKey(in, st, powerd, out80).status == SmcCallStatus::BadArgument);
}

void testChlsReadWriteAndPolicyHook()
{
    const SmcClientAccess perfPower{true, false, false};
    const SmcClientAccess powerd{true, true, false};
    const SmcClientAccess rootCli{false, false, true};
    SmcRuntimeState st{};
    st.chargeLimit = 80u;
    st.chargeFlags = 0x03u;
    uint8_t out80[kSmcKeyDataBytes]{};

    // Read CHLS key info + bytes (allowed for any opened client).
    SmcKeyData in{};
    in.key = kSmcKeyChls;
    in.data8 = kSmcCmdReadKeyInfo;
    auto r = callKey(in, st, perfPower, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.dataSize == 2u &&
          r.out.dataType == kSmcTypeHex && r.out.dataAttributes == kSmcAttrReadWrite);

    in.data8 = kSmcCmdReadBytes;
    in.dataSize = 2u;
    r = callKey(in, st, perfPower, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.out.bytes[0] == 80u && r.out.bytes[1] == 0x03u);

    // Read-only client (PerfPowerServices without soc-limit/admin) CANNOT write CHLS!
    in.data8 = kSmcCmdWriteBytes;
    in.dataSize = 2u;
    in.bytes[0] = 85u;
    in.bytes[1] = 0x01u;
    r = callKey(in, st, perfPower, out80);
    CHECK(r.status == SmcCallStatus::NotPrivileged && !r.applyChls);

    // Entitled powerd CAN write valid CHLS (0, 20, 80, 99, 100).
    for (uint8_t pct : {uint8_t(0), uint8_t(20), uint8_t(80), uint8_t(99), uint8_t(100)}) {
        in.bytes[0] = pct;
        in.bytes[1] = 0x02u;
        r = callKey(in, st, powerd, out80);
        CHECK(r.status == SmcCallStatus::Ok && r.applyChls);
        CHECK(r.chls.valid && r.chls.limit == pct && r.chls.flags == 0x02u);
    }
    // Policy normalization maps 100 -> 0 for MuyuChargePolicy (which accepts 0 or 20..99).
    CHECK(normalizeChargeLimitForPolicy(0u) == 0u);
    CHECK(normalizeChargeLimitForPolicy(80u) == 80u);
    CHECK(normalizeChargeLimitForPolicy(99u) == 99u);
    CHECK(normalizeChargeLimitForPolicy(100u) == 0u);

    // Admin CLI CAN write CHLS.
    in.bytes[0] = 75u;
    in.bytes[1] = 0x00u;
    r = callKey(in, st, rootCli, out80);
    CHECK(r.status == SmcCallStatus::Ok && r.applyChls && r.chls.limit == 75u);

    // Invalid CHLS percent (1..19, 101..255) rejected with BadArgument.
    for (uint8_t bad : {uint8_t(1), uint8_t(19), uint8_t(101), uint8_t(255)}) {
        in.bytes[0] = bad;
        r = callKey(in, st, powerd, out80);
        CHECK(r.status == SmcCallStatus::BadArgument && !r.applyChls);
    }

    // Wrong write dataSize rejected.
    in.bytes[0] = 80u;
    in.dataSize = 1u;
    CHECK(callKey(in, st, powerd, out80).status == SmcCallStatus::BadArgument);
    in.dataSize = 3u;
    CHECK(callKey(in, st, powerd, out80).status == SmcCallStatus::BadArgument);

    // State packing round-trip.
    const uint64_t packed = packSmcChargeState(80u, 0x5au, true);
    const SmcChargeState unpacked = unpackSmcChargeState(packed);
    CHECK(unpacked.valid && unpacked.limit == 80u && unpacked.flags == 0x5au);
}

void testSelectorsAndMalformedInputs()
{
    const SmcClientAccess powerd{true, true, false};
    const SmcRuntimeState st{};
    uint8_t in80[kSmcKeyDataBytes]{};
    uint8_t out80[kSmcKeyDataBytes]{};

    // Selector 0 (open) & 1 (close) no-ops with empty args.
    SmcEndpointArgs openArgs{};
    openArgs.selector = kSmcSelOpen;
    CHECK(smcEndpointCall(openArgs, st, powerd).status == SmcCallStatus::Ok);
    openArgs.selector = kSmcSelClose;
    CHECK(smcEndpointCall(openArgs, st, powerd).status == SmcCallStatus::Ok);
    // Open/close with unexpected input size rejected.
    openArgs.inputSize = 8u;
    CHECK(smcEndpointCall(openArgs, st, powerd).status == SmcCallStatus::BadArgument);

    // Unknown selector rejected.
    SmcEndpointArgs badSel{};
    badSel.selector = 3u;
    CHECK(smcEndpointCall(badSel, st, powerd).status == SmcCallStatus::Unsupported);

    // Inactive client rejected.
    SmcEndpointArgs inactive{};
    inactive.selector = kSmcSelCall;
    inactive.input = in80;
    inactive.inputSize = sizeof(in80);
    inactive.output = out80;
    inactive.outputSize = sizeof(out80);
    inactive.active = false;
    CHECK(smcEndpointCall(inactive, st, powerd).status == SmcCallStatus::BadArgument);

    // Mismatched sizes (0x50 vs 0xa8), short, or scalar/descriptor args rejected.
    SmcEndpointArgs badSize{};
    badSize.selector = kSmcSelCall;
    badSize.input = in80;
    badSize.inputSize = kSmcKeyDataBytes;
    badSize.output = out80;
    badSize.outputSize = kSmcKeyDataV2Bytes;
    CHECK(smcEndpointCall(badSize, st, powerd).status == SmcCallStatus::BadArgument);

    badSize.outputSize = kSmcKeyDataBytes;
    badSize.scalarInputCount = 1u;
    CHECK(smcEndpointCall(badSize, st, powerd).status == SmcCallStatus::BadArgument);

    badSize.scalarInputCount = 0u;
    badSize.hasOutputDescriptor = true;
    CHECK(smcEndpointCall(badSize, st, powerd).status == SmcCallStatus::BadArgument);

    // Unknown key returns 0x84 (kSmcResultNotFound).
    SmcKeyData unk{};
    unk.key = smcFourCC('T', 'C', '0', 'P');
    unk.data8 = kSmcCmdReadBytes;
    auto r = callKey(unk, st, powerd, out80);
    CHECK(r.status == SmcCallStatus::Ok && !r.knownKey && r.out.result == kSmcResultNotFound);

    // Unsupported command on known key returns Unsupported.
    SmcKeyData badCmd{};
    badCmd.key = kSmcKeyChls;
    badCmd.data8 = 0x7fu;
    CHECK(callKey(badCmd, st, powerd, out80).status == SmcCallStatus::Unsupported);

    // FourCC formatter.
    char name[5]{};
    formatSmcFourCC(kSmcKeyChls, name);
    CHECK(std::strcmp(name, "CHLS") == 0);
    formatSmcFourCC(0x00417f01u, name);
    CHECK(std::strcmp(name, "?A??") == 0);
}

}  // namespace

int main()
{
    testOpenAndWritePrivileges();
    testFiniteKeyEnumerationAndKeyCount();
    testMshpBsecGaugeKeys();
    testChlsReadWriteAndPolicyHook();
    testSelectorsAndMalformedInputs();
    if (gFailures == 0) {
        std::printf("PASS: smc_host (all checks passed)\n");
        return 0;
    }
    std::fprintf(stderr, "FAIL: %d check(s) failed\n", gFailures);
    return 1;
}
