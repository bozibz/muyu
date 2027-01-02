/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * minimal_acm_host.c — Standalone ASan/UBSan host regression suite for
 * MinimalAppleACMAbi & MinimalAppleACMRegistry (HKDF-SHA256 + AES-256-GCM
 * dataType=7 v2 unwrap, 300s TTL, policy filtering, context/env lifecycle).
 * Adapted from TongHuaQWQ/MinimalAppleACM (4869843, BSD-2-Clause-Patent).
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../MinimalAppleACMRegistry.c"

static void test_abi_layout(void) {
    assert(sizeof(MinimalACMCommandHeader) == MINIMAL_ACM_MIN_COMMAND_SIZE);
    assert(sizeof(MinimalACMCommandHeader) == 8u);
    assert(offsetof(MinimalACMCommandHeader, version) == 0u);
    assert(offsetof(MinimalACMCommandHeader, command) == 4u);
    assert(sizeof(MinimalACMResponseHeader) == 8u);
    assert(offsetof(MinimalACMResponseHeader, status) == 0u);
    assert(offsetof(MinimalACMResponseHeader, payloadLen) == 4u);
    assert(kMinimalACMSelectorCount == 3);
}

static void test_perform_command_audit_and_bounds(void) {
    MinimalACMRegistry reg;
    minimal_acm_registry_init(&reg);

    uint8_t tiny[4] = {1, 2, 3, 4};
    uint8_t outBuf[32];
    size_t outSize = sizeof(outBuf);
    MinimalACMCommandHeader hdr;
    bool shouldLog = false, isNewEntry = false;
    uint32_t hits = 0;

    int32_t rc = minimal_acm_registry_perform_command(
        &reg, 2u, tiny, sizeof(tiny), outBuf, &outSize, 0u,
        &hdr, &shouldLog, &hits, &isNewEntry);
    assert(rc == kMinimalACMStatusInvalidParam);
    assert(reg.totalPerformCommands == 0u && !shouldLog && !isNewEntry);

    uint8_t req[16];
    memset(req, 0, sizeof(req));
    MinimalACMCommandHeader inHdr = { .version = 0x53435244u, .command = 0x11u, .reserved = {0, 0, 2} };
    memcpy(req, &inHdr, sizeof(inHdr));

    outSize = sizeof(outBuf);
    rc = minimal_acm_registry_perform_command(
        &reg, 2u, req, sizeof(req), outBuf, &outSize, kMinimalACMFlagOutDescriptor,
        &hdr, &shouldLog, &hits, &isNewEntry);
    assert(rc == kMinimalACMStatusNotSupported);
    assert(hdr.version == 0x53435244u && hdr.command == 0x11u);
    assert(shouldLog && isNewEntry && hits == 1u && outSize == 0u);

    for (uint32_t i = 2; i <= 64u; ++i) {
        outSize = sizeof(outBuf);
        rc = minimal_acm_registry_perform_command(
            &reg, 2u, req, sizeof(req), outBuf, &outSize, kMinimalACMFlagOutDescriptor,
            &hdr, &shouldLog, &hits, &isNewEntry);
        assert(rc == kMinimalACMStatusNotSupported && !isNewEntry && hits == i);
        assert(shouldLog == (i <= 8u || i == 64u));
    }

    char formatted[512];
    size_t flen = minimal_acm_registry_format_audit(&reg, formatted, sizeof(formatted));
    assert(flen > 0u && strstr(formatted, "cmd=0x11") != NULL && strstr(formatted, "hits=64") != NULL);
}

static void test_mode3_context_lifecycle(void) {
    MinimalACMRegistry reg;
    minimal_acm_registry_init(&reg);

    MinimalACMCommandHeader hdr;
    bool shouldLog = false, isNew = false;
    uint32_t hits = 0;

    uint8_t probeReq[9] = { 0x44, 0x52, 0x43, 0x53, 0x16, 0x00, 0x00, 0x02, 0x02 };
    uint8_t probeOut[1] = { 0xff };
    size_t probeOutSz = sizeof(probeOut);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, probeReq, sizeof(probeReq), probeOut, &probeOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(probeOutSz == 1u && probeOut[0] == 0u);

    uint8_t createReq[8] = { 0x44, 0x52, 0x43, 0x53, 0x24, 0x00, 0x00, 0x02 };
    uint8_t createOut[21];
    memset(createOut, 0, sizeof(createOut));
    size_t createOutSz = sizeof(createOut);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, createReq, sizeof(createReq), createOut, &createOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(createOutSz == 21u && memcmp(createOut, "UKEACM", 6) == 0);
    assert(minimal_acm_context_active_count(&reg) == 1u);
    assert(minimal_acm_context_exists_bytes(&reg, createOut));

    uint8_t getReq[33];
    memset(getReq, 0, sizeof(getReq));
    memcpy(getReq, "DRCS", 4);
    getReq[4] = kMinimalACMCmdContextGetData;
    memcpy(getReq + 8, createOut, 16);
    getReq[24] = 13u;
    getReq[28] = 1u;
    uint8_t lenBuf[4] = {0};
    size_t getOutSz = sizeof(lenBuf);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, getReq, sizeof(getReq), lenBuf, &getOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(getOutSz == 4u && lenBuf[0] == 32u);

    getReq[28] = 0u;
    uint8_t seed1[32] = {0}, seed2[32] = {0};
    getOutSz = sizeof(seed1);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, getReq, sizeof(getReq), seed1, &getOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess && getOutSz == 32u);
    getOutSz = sizeof(seed2);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, getReq, sizeof(getReq), seed2, &getOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess && memcmp(seed1, seed2, 32) == 0);

    /* Property query (propertyId != 0) must fail closed with NotFound */
    getReq[24] = 7u;
    getReq[26] = 1u;
    getOutSz = sizeof(seed2);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, getReq, sizeof(getReq), seed2, &getOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusNotFound && getOutSz == 0u);

    /* GetEnvVar(69 = ACMPoolInfo) */
    uint8_t envGetReq[12] = { 'D','R','C','S', 0x19, 0, 0, 2, 69u, 0, 0, 0 };
    uint8_t poolOut[128];
    size_t poolOutSz = sizeof(poolOut);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, envGetReq, sizeof(envGetReq), poolOut, &poolOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(poolOutSz == MINIMAL_ACM_POOL_INFO_OUTSIZE && poolOut[4] == 1u);

    /* Delete context */
    uint8_t delReq[24];
    memcpy(delReq, "DRCS", 4);
    delReq[4] = kMinimalACMCmdContextDelete;
    delReq[5] = delReq[6] = 0; delReq[7] = 2;
    memcpy(delReq + 8, createOut, 16);
    size_t delOutSz = 0;
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, delReq, sizeof(delReq), NULL, &delOutSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(minimal_acm_context_active_count(&reg) == 0u);
}

static void test_dt7_transport_v2_decrypt(void) {
    MinimalACMRegistry reg;
    minimal_acm_registry_init(&reg);

    /* Verified macOS 27.3 LAContext setCredential(-5, "ABCDEF") vector (hid=20). */
    reg.nextHandleId = 20u;
    uint8_t handle[16];
    assert(minimal_acm_context_create_bytes(&reg, 501u, 0u, handle));

    static const uint8_t kSeed13[32] = {
        0x8f,0x4e,0x2c,0x13,0x6f,0xda,0x80,0xa1,0x12,0xcd,0x73,0xab,0x49,0x8e,0x42,0x99,
        0x9f,0x39,0x8b,0x7c,0x06,0x79,0x1f,0x9d,0xc7,0xa7,0x31,0x43,0x28,0xb3,0xe0,0xe8
    };
    static const uint8_t kBlob7[39] = {
        0x02,
        0xa8,0x2a,0xd7,0xf4,0x03,0xff,0xb0,0x13,0xe5,0x93,0x5d,0xa9,0x3e,0xfd,0xbc,0x9e,
        0x9b,0xad,0xf5,0x0d,0x7c,0x5a,
        0x5a,0x85,0xbd,0x63,0xaf,0xc5,0xe4,0x10,0x9f,0xa8,0xf0,0x4f,0x40,0x7c,0x4e,0x8a
    };

    MinimalACMCommandHeader hdr;
    bool shouldLog = false, isNew = false;
    uint32_t hits = 0;
    size_t outSz = 0;

    uint8_t set13[32 + 32];
    memset(set13, 0, sizeof(set13));
    memcpy(set13, "DRCS", 4);
    set13[4] = kMinimalACMCmdContextSetData;
    memcpy(set13 + 8, handle, 16);
    set13[24] = 13u; set13[28] = 32u;
    memcpy(set13 + 32, kSeed13, 32);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, set13, sizeof(set13), NULL, &outSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);

    uint8_t set7[32 + 39];
    memset(set7, 0, sizeof(set7));
    memcpy(set7, "DRCS", 4);
    set7[4] = kMinimalACMCmdContextSetData;
    memcpy(set7 + 8, handle, 16);
    set7[24] = 7u; set7[28] = 39u;
    memcpy(set7 + 32, kBlob7, 39);
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, set7, sizeof(set7), NULL, &outSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);

    uint8_t plain[64];
    size_t plainLen = 0;
    assert(minimal_acm_context_copy_passphrase(&reg, handle, plain, sizeof(plain), &plainLen) == kMinimalACMStatusSuccess);
    assert(plainLen == 6u && memcmp(plain, "ABCDEF", 6u) == 0);

    /* Tamper 1 bit of GCM tag -> MUST fail closed (NotFound). */
    set7[32 + 38] ^= 0x01u;
    assert(minimal_acm_registry_perform_command(
        &reg, 3u, set7, sizeof(set7), NULL, &outSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    plainLen = 0;
    assert(minimal_acm_context_copy_passphrase(&reg, handle, plain, sizeof(plain), &plainLen) == kMinimalACMStatusNotFound);
    assert(plainLen == 0u);
}

static void run_verify_policy(MinimalACMRegistry *reg,
                              const uint8_t handle[16],
                              const char *policyName,
                              uint64_t nowSec,
                              uint32_t *outSatisfied,
                              uint32_t *outState) {
    uint8_t req[24 + 128];
    memset(req, 0, sizeof(req));
    memcpy(req, "DRCS", 4);
    req[4] = kMinimalACMCmdVerifyPolicy;
    memcpy(req + 8, handle, 16);
    size_t plen = strlen(policyName);
    memcpy(req + 24, policyName, plen + 1u);

    uint8_t out[MINIMAL_ACM_VERIFY_POLICY_OUTSIZE];
    memset(out, 0xff, sizeof(out));
    size_t outSz = sizeof(out);
    MinimalACMCommandHeader hdr;
    bool shouldLog = false, isNew = false;
    uint32_t hits = 0;
    assert(minimal_acm_registry_perform_command_ex(
        reg, 3u, nowSec, req, 24u + plen + 1u, out, &outSz, 0u,
        &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(outSz == MINIMAL_ACM_VERIFY_POLICY_OUTSIZE);
    *outSatisfied = (uint32_t)out[0] | ((uint32_t)out[1] << 8) |
                    ((uint32_t)out[2] << 16) | ((uint32_t)out[3] << 24);
    *outState = (uint32_t)out[8] | ((uint32_t)out[9] << 8) |
                ((uint32_t)out[10] << 16) | ((uint32_t)out[11] << 24);
}

static void test_verified_policy_reuse_and_ttl(void) {
    MinimalACMRegistry reg;
    minimal_acm_registry_init(&reg);

    uint8_t handle[16];
    assert(minimal_acm_context_create_bytes(&reg, 501u, 0u, handle));

    uint32_t sat = 99u, st = 99u;
    run_verify_policy(&reg, handle, "DeviceOwnerAuthentication", 1000u, &sat, &st);
    assert(sat == 0u && st == 0u);

    assert(minimal_acm_context_attach_verified_passphrase_ex(
        &reg, handle, (const uint8_t *)"secret", 6u, 1000u) == kMinimalACMStatusSuccess);
    run_verify_policy(&reg, handle, "DeviceOwnerAuthentication", 1299u, &sat, &st);
    assert(sat == 1u && st == 2u);
    run_verify_policy(&reg, handle, "DeviceOwnerAuthenticationWithBiometricsOrPasscode", 1299u, &sat, &st);
    assert(sat == 1u && st == 2u);

    /* Biometrics-only and Watch policies remain Fail-Closed */
    run_verify_policy(&reg, handle, "DeviceOwnerAuthenticationWithBiometrics", 1299u, &sat, &st);
    assert(sat == 0u && st == 0u);
    run_verify_policy(&reg, handle, "DeviceOwnerAuthenticationWithWatch", 1299u, &sat, &st);
    assert(sat == 0u && st == 0u);

    /* After 300s monotonic TTL, verified reuse expires and wipes */
    run_verify_policy(&reg, handle, "DeviceOwnerAuthentication", 1301u, &sat, &st);
    assert(sat == 0u && st == 0u);
}

int main(void) {
    test_abi_layout();
    test_perform_command_audit_and_bounds();
    test_mode3_context_lifecycle();
    test_dt7_transport_v2_decrypt();
    test_verified_policy_reuse_and_ttl();
    printf("minimal_acm_host: all passed\n");
    return 0;
}
