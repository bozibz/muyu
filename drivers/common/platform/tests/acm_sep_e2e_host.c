/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * acm_sep_e2e_host.c — End-to-end ASan/UBSan host integration test linking the
 * real MinimalAppleACMRegistry.c (HKDF-SHA256 + AES-256-GCM dataType=7 v2 unwrap)
 * with the real MinimalAppleSEPRegistry.c (OpenDirectory PBKDF2-SHA512 verifier
 * + lockout + 3-phase lock-free ACM bridge).
 */
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "../MinimalAppleACMRegistry.c"
#include "../MinimalAppleSEPRegistry.c"

static int32_t e2e_acm_is_ready(void *ctx) {
    return ctx ? 1 : 0;
}

static int32_t e2e_acm_copy(void *ctx, const uint8_t handle[16],
                            uint8_t *outPass, size_t outCap, size_t *outLen) {
    return minimal_acm_context_copy_passphrase((const MinimalACMRegistry *)ctx,
                                               handle, outPass, outCap, outLen);
}

static int32_t e2e_acm_attach(void *ctx, const uint8_t handle[16],
                              const uint8_t *pass, size_t passLen) {
    return minimal_acm_context_attach_verified_passphrase_ex((MinimalACMRegistry *)ctx,
                                                             handle, pass, passLen, 1000u);
}

static size_t build_packed_2slot(uint8_t *out, const void *s0, uint32_t s0Len,
                                 const void *s1, uint32_t s1Len) {
    uint32_t count = s1 ? 2u : 1u;
    out[0] = (uint8_t)(count & 0xffu); out[1] = 0; out[2] = 0; out[3] = 0;
    out[4] = (uint8_t)(s0Len & 0xffu); out[5] = (uint8_t)((s0Len >> 8) & 0xffu);
    out[6] = 0; out[7] = 0;
    if (s0 && s0Len > 0u) memcpy(out + 8u, s0, s0Len);
    size_t pos = 8u + (((size_t)s0Len + 3u) & ~(size_t)3u);
    if (s1) {
        out[pos + 0] = (uint8_t)(s1Len & 0xffu); out[pos + 1] = (uint8_t)((s1Len >> 8) & 0xffu);
        out[pos + 2] = 0; out[pos + 3] = 0;
        memcpy(out + pos + 4u, s1, s1Len);
        pos += 4u + s1Len;
    }
    return pos;
}

int main(void) {
    MinimalACMRegistry acm;
    MinimalSepRegistry sep;
    minimal_acm_registry_init(&acm);
    uint8_t seed[16] = {1, 3, 5, 7, 9, 11, 13, 15, 2, 4, 6, 8, 10, 12, 14, 16};
    assert(minimal_sep_registry_init(&sep, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    const MinimalSepAcmBridgeOps bridgeOps = {
        .isReady = e2e_acm_is_ready,
        .copyPassphrase = e2e_acm_copy,
        .attachVerifiedPassphrase = e2e_acm_attach
    };
    minimal_sep_set_acm_bridge(&sep, &bridgeOps, &acm, 1u);
    assert(minimal_sep_get_acm_link_mode(&sep) == kMinimalSepAcmLinkLinked);

    /* Enroll PBKDF2-HMAC-SHA512 verifier for "ABCDEF" (matching live macOS 27.3 dt=7 vector). */
    uint8_t odSalt[32];
    for (size_t i = 0; i < sizeof(odSalt); ++i) odSalt[i] = (uint8_t)(0x40u + i);
    uint8_t expectedHash[64];
    pbkdf2_hmac_sha512_block1((const uint8_t *)"ABCDEF", 6u, odSalt, sizeof(odSalt), 2000u, expectedHash);

    MinimalSepPbkdf2VerifierReq vreq;
    memset(&vreq, 0, sizeof(vreq));
    vreq.handle = kMinimalSepKeybagSession;
    vreq.iterations = 2000u;
    vreq.saltLen = 32u;
    vreq.hashLen = 64u;
    memcpy(vreq.salt, odSalt, 32u);
    memcpy(vreq.expectedHash, expectedHash, 64u);
    assert(minimal_sep_set_pbkdf2_verifier(&sep, &vreq) == kMinimalSepStatusSuccess);

    /* Populate ACM context hid=20 with verified macOS 27.3 dt=13 seed + dt=7 AES-256-GCM blob ("ABCDEF"). */
    acm.nextHandleId = 20u;
    uint8_t handle[16];
    assert(minimal_acm_context_create_bytes(&acm, 501u, 0u, handle));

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
    assert(minimal_acm_registry_perform_command_ex(&acm, 3u, 1000u, set13, sizeof(set13),
                                                   NULL, &outSz, 0u, &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);

    uint8_t set7[32 + 39];
    memset(set7, 0, sizeof(set7));
    memcpy(set7, "DRCS", 4);
    set7[4] = kMinimalACMCmdContextSetData;
    memcpy(set7 + 8, handle, 16);
    set7[24] = 7u; set7[28] = 39u;
    memcpy(set7 + 32, kBlob7, 39);
    assert(minimal_acm_registry_perform_command_ex(&acm, 3u, 1000u, set7, sizeof(set7),
                                                   NULL, &outSz, 0u, &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);

    /* Before SEP verification, VerifyPolicy("DeviceOwnerAuthentication") MUST fail closed. */
    uint8_t polReq[24 + 32];
    memset(polReq, 0, sizeof(polReq));
    memcpy(polReq, "DRCS", 4);
    polReq[4] = kMinimalACMCmdVerifyPolicy;
    memcpy(polReq + 8, handle, 16);
    memcpy(polReq + 24, "DeviceOwnerAuthentication", 26);
    uint8_t polOut[MINIMAL_ACM_VERIFY_POLICY_OUTSIZE];
    size_t polOutSz = sizeof(polOut);
    assert(minimal_acm_registry_perform_command_ex(&acm, 3u, 1000u, polReq, 24u + 26u,
                                                   polOut, &polOutSz, 0u, &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(polOut[0] == 0u);

    /* Trigger AKS sel=42 packed 2-slot UKEACM handle -> SEP unwraps dt=7 via ACM, verifies PBKDF2-SHA512, attaches! */
    uint8_t packed[64];
    size_t packedLen = build_packed_2slot(packed, handle, 16u, handle, 16u);
    MinimalSepAcmLinkMode linkMode = kMinimalSepAcmLinkStandalone;
    uint8_t usedFallback = 1u;
    assert(minimal_sep_verify_aks_password(&sep, -3, 0u, 1u, packed, packedLen, 1000u,
                                           &linkMode, &usedFallback) == kMinimalSepStatusSuccess);
    assert(linkMode == kMinimalSepAcmLinkLinked && usedFallback == 0u);
    assert(sep.acmResolveHits == 1u && sep.acmAttachHits == 1u);

    /* Now VerifyPolicy("DeviceOwnerAuthentication") succeeds within 300s TTL! */
    polOutSz = sizeof(polOut);
    assert(minimal_acm_registry_perform_command_ex(&acm, 3u, 1200u, polReq, 24u + 26u,
                                                   polOut, &polOutSz, 0u, &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(polOut[0] == 1u && polOut[8] == 2u);

    /* Expired past 300s TTL -> fails closed again. */
    polOutSz = sizeof(polOut);
    assert(minimal_acm_registry_perform_command_ex(&acm, 3u, 1301u, polReq, 24u + 26u,
                                                   polOut, &polOutSz, 0u, &hdr, &shouldLog, &hits, &isNew) == kMinimalACMStatusSuccess);
    assert(polOut[0] == 0u && polOut[8] == 0u);

    minimal_sep_registry_destroy(&sep);
    printf("acm_sep_e2e_host: all passed\n");
    return 0;
}
