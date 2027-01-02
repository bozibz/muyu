/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * minimal_sep_host.c — Standalone ASan/UBSan host regression suite for
 * MinimalAppleSEP (0.2.0-hardened), read-only QTEE SMC + JEDEC UFS RPMB
 * READ_WRITE_COUNTER attestation (MinimalAppleSEPQteeRpmb.h), and OpenDirectory
 * PBKDF2-SHA512 sync core (muyu_sep_sync_core.h).
 * Adapted from TongHuaQWQ/MinimalAppleSEP (2662e83, BSD-2-Clause-Patent).
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "../MinimalAppleSEPRegistry.c"
#include "../MinimalAppleSEPQteeRpmb.h"
#include "../../../../userland/sep-sync/muyu_sep_sync_core.h"

/* ---------------- Core MinimalAppleSEPRegistry Tests ---------------- */

static void test_qtee_and_platform_fail_closed_without_hooks(void) {
    MinimalSepRegistry reg;
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_qtee_backend(), NULL) == kMinimalSepStatusUnsupported);
    assert(reg.rootKeyReady == 0u);
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_platform_backend(), NULL) == kMinimalSepStatusUnsupported);
    assert(reg.rootKeyReady == 0u);
}

static void test_audit_only_mode_fail_closed(void) {
    MinimalSepRegistry reg;
    assert(minimal_sep_registry_init(&reg, 2u, minimal_sep_software_backend(), NULL) == kMinimalSepStatusSuccess);

    MinimalSepCapabilities caps;
    assert(minimal_sep_get_capabilities(&reg, &caps) == kMinimalSepStatusSuccess);
    assert(caps.abiVersion == MINIMAL_SEP_ABI_VERSION && caps.mode == 2u);
    assert(caps.backendKind == kMinimalSepBackendSoftware);
    assert((caps.capabilities & (kMinimalSepCapQteeTransport | kMinimalSepCapUfsRpmb)) == 0u);
    assert((caps.capabilities & kMinimalSepCapNonceSealing) != 0u);

    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = kMinimalSepKeybagSession;
    req.secretLen = 6u;
    memcpy(req.secret, "unixnu", 6u);
    assert(minimal_sep_set_secret(&reg, &req, 100u) == kMinimalSepStatusUnsupported);

    MinimalSepVerifyResp resp;
    assert(minimal_sep_verify_secret(&reg, &req, 100u, &resp) == kMinimalSepStatusUnsupported);
    minimal_sep_registry_destroy(&reg);
}

static void test_keybag3_lockout_rotation_and_sealing(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    uint64_t now = 1000u;
    MinimalSepSecretReq req;
    memset(&req, 0, sizeof(req));
    req.handle = kMinimalSepKeybagSession;
    req.secretLen = 6u;
    memcpy(req.secret, "unixnu", 6u);
    assert(minimal_sep_set_secret(&reg, &req, now) == kMinimalSepStatusSuccess);

    MinimalSepSecretReq bad = req;
    memcpy(bad.secret, "wrong!", 6u);
    MinimalSepVerifyResp resp;
    for (uint32_t i = 0; i < MINIMAL_SEP_MAX_FAIL_STREAK; ++i) {
        assert(minimal_sep_verify_secret(&reg, &bad, now, &resp) == kMinimalSepStatusBadSecret);
    }
    assert(minimal_sep_verify_secret(&reg, &req, now + 10u, &resp) == kMinimalSepStatusLocked);
    assert(resp.backoffSec == MINIMAL_SEP_LOCKOUT_SECONDS - 10u);

    /* Nonce-randomized MSE2 sealing + handle binding + tamper rejection */
    const char *msg = "muyu-sep-vault-payload";
    uint8_t b1[256], b2[256], plain[256];
    size_t l1 = 0u, l2 = 0u, pl = 0u;
    assert(minimal_sep_seal_blob(&reg, kMinimalSepKeybagSession, NULL,
                                 (const uint8_t *)msg, strlen(msg), b1, sizeof(b1), &l1) == kMinimalSepStatusSuccess);
    assert(minimal_sep_seal_blob(&reg, kMinimalSepKeybagSession, NULL,
                                 (const uint8_t *)msg, strlen(msg), b2, sizeof(b2), &l2) == kMinimalSepStatusSuccess);
    assert(l1 == l2 && memcmp(b1, b2, l1) != 0);
    assert(minimal_sep_unseal_blob(&reg, kMinimalSepKeybagSession, b1, l1, plain, sizeof(plain), &pl) == kMinimalSepStatusSuccess);
    assert(pl == strlen(msg) && memcmp(plain, msg, pl) == 0);
    assert(minimal_sep_unseal_blob(&reg, kMinimalSepKeybagSystem, b1, l1, plain, sizeof(plain), &pl) == kMinimalSepStatusBadSecret);
    b1[l1 - 1u] ^= 0x01u;
    assert(minimal_sep_unseal_blob(&reg, kMinimalSepKeybagSession, b1, l1, plain, sizeof(plain), &pl) == kMinimalSepStatusBadSecret);

    minimal_sep_registry_destroy(&reg);
}

static void test_pbkdf2_sha512_od_verifier_and_sync_core(void) {
    MinimalSepRegistry reg;
    uint8_t seed[16] = {9,8,7,6,5,4,3,2,1,0,1,2,3,4,5,6};
    assert(minimal_sep_registry_init(&reg, 3u, minimal_sep_software_backend(), seed) == kMinimalSepStatusSuccess);

    static const uint8_t kDk1[64] = {
        0x0du, 0x5fu, 0x1cu, 0x08u, 0x51u, 0xe1u, 0x1cu, 0x8cu, 0x62u, 0xcfu, 0xc5u, 0x14u, 0x92u, 0x13u, 0x39u, 0xd7u,
        0x58u, 0xc9u, 0x44u, 0x81u, 0x36u, 0x47u, 0x2au, 0xecu, 0x8fu, 0x23u, 0x5eu, 0x42u, 0x9bu, 0xc3u, 0xdau, 0xadu,
        0x76u, 0xc7u, 0x09u, 0xa9u, 0x17u, 0xa8u, 0x12u, 0x0fu, 0x2au, 0xe0u, 0x39u, 0x7cu, 0xadu, 0x0eu, 0xe5u, 0x28u,
        0xfcu, 0x66u, 0x8eu, 0x1fu, 0x80u, 0x58u, 0x62u, 0xedu, 0xcbu, 0xd5u, 0x59u, 0x82u, 0x2bu, 0xcau, 0xd5u, 0x73u
    };
    static const uint8_t kDk2[64] = {
        0x90u, 0xe3u, 0x6bu, 0x32u, 0xa5u, 0x7eu, 0xfeu, 0x85u, 0xd1u, 0xc6u, 0x36u, 0x30u, 0x59u, 0xe0u, 0xdeu, 0x99u,
        0x3fu, 0x83u, 0xb4u, 0x74u, 0x87u, 0xefu, 0x91u, 0x85u, 0x40u, 0xcau, 0xa3u, 0x20u, 0x68u, 0xc3u, 0xe8u, 0xbcu,
        0x75u, 0xf0u, 0xfau, 0xedu, 0xc3u, 0x5bu, 0x2eu, 0x13u, 0x15u, 0xcdu, 0xe2u, 0x5bu, 0xb9u, 0xbdu, 0x78u, 0x49u,
        0xabu, 0x28u, 0xf3u, 0x04u, 0x9eu, 0x02u, 0x35u, 0x3du, 0x32u, 0x58u, 0xadu, 0x08u, 0x8fu, 0xc6u, 0x7fu, 0xadu
    };

    /* Validate userland muyu_sep_sync_core.h helpers */
    assert(muyu_sep_is_local_user_plist_name("alice.plist") == 1);
    assert(muyu_sep_is_local_user_plist_name("root.plist") == 0);
    assert(muyu_sep_is_local_user_plist_name("daemon.plist") == 0);
    assert(muyu_sep_is_local_user_plist_name("nobody.plist") == 0);
    assert(muyu_sep_is_local_user_plist_name("_spotlight.plist") == 0);
    assert(muyu_sep_is_local_user_plist_name(".hidden.plist") == 0);
    assert(muyu_sep_is_local_user_plist_name("alice.txt") == 0);

    uint8_t parsedHex[4];
    size_t parsedLen = 0u;
    assert(muyu_sep_parse_hex("deadBEEF", parsedHex, sizeof(parsedHex), &parsedLen) == 0);
    assert(parsedLen == 4u && parsedHex[0] == 0xde && parsedHex[3] == 0xef);
    assert(muyu_sep_parse_hex("abc", parsedHex, sizeof(parsedHex), &parsedLen) != 0);
    assert(muyu_sep_parse_hex("zzzz", parsedHex, sizeof(parsedHex), &parsedLen) != 0);

    uint8_t salt[32];
    for (size_t i = 0; i < 32u; ++i) salt[i] = (uint8_t)i;
    MinimalSepPbkdf2VerifierReq vreq;
    /* Reject uid < 500 or out-of-range iterations */
    assert(muyu_sep_build_pbkdf2_req(kMinimalSepKeybagSession, 0u, 2000u, salt, 32u, kDk1, 64u, &vreq) != 0);
    assert(muyu_sep_build_pbkdf2_req(kMinimalSepKeybagSession, 501u, 100u, salt, 32u, kDk1, 64u, &vreq) != 0);
    assert(muyu_sep_build_pbkdf2_req(kMinimalSepKeybagSession, 501u, 2000u, salt, 32u, kDk1, 64u, &vreq) == 0);

    assert(minimal_sep_set_pbkdf2_verifier(&reg, &vreq) == kMinimalSepStatusSuccess);
    assert(minimal_sep_set_pbkdf2_verifier(&reg, &vreq) == kMinimalSepStatusSuccess);

    /* Lock-split snapshot + outside-lock eval + finish_verify */
    MinimalSepVerifierSnapshot snap;
    MinimalSepVerifyResp resp;
    assert(minimal_sep_snapshot_verifier(&reg, kMinimalSepKeybagSession, 3000u, &snap, &resp) == kMinimalSepStatusSuccess);
    int matched = minimal_sep_eval_verifier(&snap, (const uint8_t *)"custom-pass-2026!", 17u);
    assert(matched == 1);
    minimal_sep_wipe_verifier_snapshot(&snap);
    assert(minimal_sep_finish_verify(&reg, kMinimalSepKeybagSession, 3000u, matched, &resp) == kMinimalSepStatusSuccess);
    assert(resp.verified == 1u);

    /* Rotate verifier to kDk2 */
    assert(muyu_sep_build_pbkdf2_req(kMinimalSepKeybagSession, 501u, 2000u, salt, 32u, kDk2, 64u, &vreq) == 0);
    assert(minimal_sep_set_pbkdf2_verifier(&reg, &vreq) == kMinimalSepStatusSuccess);

    MinimalSepSecretReq sreq;
    memset(&sreq, 0, sizeof(sreq));
    sreq.handle = kMinimalSepKeybagSession;
    sreq.secretLen = 17u;
    memcpy(sreq.secret, "custom-pass-2026!", 17u);
    assert(minimal_sep_verify_secret(&reg, &sreq, 3001u, &resp) == kMinimalSepStatusBadSecret);

    memset(&sreq, 0, sizeof(sreq));
    sreq.handle = kMinimalSepKeybagSession;
    sreq.secretLen = 16u;
    memcpy(sreq.secret, "rotated-pass-999", 16u);
    assert(minimal_sep_verify_secret(&reg, &sreq, 3002u, &resp) == kMinimalSepStatusSuccess);
    assert(resp.verified == 1u && resp.failedCount == 0u);

    minimal_sep_registry_destroy(&reg);
}

/* ---------------- Read-only QTEE SMC + JEDEC UFS RPMB Counter Check Tests ---------------- */
typedef struct {
    uint8_t  chipId[16];
    size_t   chipIdLen;
    int      chipOk;
    int64_t  scmX0;
    uint64_t scmX1;
    int      failDev;
    int      failGeo;
    int      failUnit;
    uint8_t  relWrSecC;
    uint32_t writeCounter;
    uint16_t rspType;
    uint16_t rspResult;
    int      corruptNonce;
    int      zeroMac;
    uint32_t scsiOutStatus;
    uint32_t scsiInStatus;
    uint8_t  lastNonce[16];
    uint32_t outCalls;
    uint32_t inCalls;
} MockQteeHw;

static int mock_read_chip(void *ctx, uint8_t out[32], size_t *outLen) {
    MockQteeHw *hw = (MockQteeHw *)ctx;
    if (!hw->chipOk) return 0;
    memcpy(out, hw->chipId, hw->chipIdLen);
    *outLen = hw->chipIdLen;
    return 1;
}

static int mock_qtee_shm(void *ctx, MinimalSepQteeScmResult *outRes) {
    MockQteeHw *hw = (MockQteeHw *)ctx;
    outRes->x0 = hw->scmX0;
    outRes->x1 = hw->scmX1;
    outRes->x2 = 0;
    outRes->x3 = 0;
    return 0;
}

static int mock_ufs_desc(void *ctx, uint8_t idn, uint8_t index, void *dst,
                         uint32_t maxBytes, uint32_t *actualBytes) {
    MockQteeHw *hw = (MockQteeHw *)ctx;
    uint8_t *b = (uint8_t *)dst;
    memset(b, 0, maxBytes);
    if (idn == MINIMAL_SEP_UFS_DESC_DEV) {
        if (hw->failDev) return -1;
        b[0] = 0x40; b[1] = 0x00; b[0x16] = 0x02;
        for (unsigned i = 2; i < 0x40u; ++i) if (i != 0x16) b[i] = (uint8_t)(0x10u + i);
        *actualBytes = 0x40u;
        return 0;
    }
    if (idn == MINIMAL_SEP_UFS_DESC_GEO) {
        if (hw->failGeo) return -1;
        b[0] = 0x48; b[1] = 0x07; b[23] = hw->relWrSecC;
        *actualBytes = 0x48u;
        return 0;
    }
    if (idn == MINIMAL_SEP_UFS_DESC_UNIT && index == MINIMAL_SEP_UFS_WLUN_RPMB) {
        if (hw->failUnit) return -1;
        b[0] = 0x23; b[1] = 0x02;
        for (unsigned i = 2; i < 0x23u; ++i) b[i] = (uint8_t)(0x30u + i);
        *actualBytes = 0x23u;
        return 0;
    }
    if (idn == MINIMAL_SEP_UFS_DESC_STRING && index == 0x02u) {
        static const char kSer[] = "MUYU-UFS-SERIAL-001";
        memcpy(b, kSer, sizeof(kSer) - 1u);
        *actualBytes = (uint32_t)(sizeof(kSer) - 1u);
        return 0;
    }
    return -1;
}

static int mock_ufs_rpmb_scsi(void *ctx, const uint8_t *cdb, uint32_t cdbLen, int direction,
                              void *buf, uint32_t bytes, uint32_t *scsiStatus) {
    MockQteeHw *hw = (MockQteeHw *)ctx;
    assert(cdb != NULL && scsiStatus != NULL);
    if (cdbLen == 6u && cdb[0] == 0x00u && direction == 0) {
        *scsiStatus = 0u;
        return 0;
    }
    /* STRICT READ-ONLY INVARIANT: only 0xB5 OUT with reqType=0x0002 (READ_WRITE_COUNTER) and 0xA2 IN! */
    if (cdbLen == 12u && cdb[0] == 0xb5u && direction == 1) {
        hw->outCalls++;
        assert(bytes == MINIMAL_SEP_RPMB_FRAME_BYTES && buf != NULL);
        const uint8_t *req = (const uint8_t *)buf;
        uint16_t reqType = (uint16_t)(((uint16_t)req[510] << 8) | req[511]);
        assert(reqType == MINIMAL_SEP_RPMB_REQ_READ_WC);  /* NEVER 0x0001 key-prog or 0x0003 write! */
        memcpy(hw->lastNonce, req + MINIMAL_SEP_RPMB_NONCE_OFF, MINIMAL_SEP_RPMB_NONCE_LEN);
        *scsiStatus = hw->scsiOutStatus;
        return 0;
    }
    if (cdbLen == 12u && cdb[0] == 0xa2u && direction == 2) {
        hw->inCalls++;
        assert(bytes == MINIMAL_SEP_RPMB_FRAME_BYTES && buf != NULL);
        uint8_t *rsp = (uint8_t *)buf;
        memset(rsp, 0, MINIMAL_SEP_RPMB_FRAME_BYTES);
        if (!hw->zeroMac) {
            for (unsigned i = 0; i < MINIMAL_SEP_RPMB_MAC_LEN; ++i) {
                rsp[MINIMAL_SEP_RPMB_MAC_OFF + i] = (uint8_t)(0xa5u ^ i);
            }
        }
        memcpy(rsp + MINIMAL_SEP_RPMB_NONCE_OFF, hw->lastNonce, MINIMAL_SEP_RPMB_NONCE_LEN);
        if (hw->corruptNonce) rsp[MINIMAL_SEP_RPMB_NONCE_OFF] ^= 0x80u;
        rsp[500] = (uint8_t)(hw->writeCounter >> 24);
        rsp[501] = (uint8_t)(hw->writeCounter >> 16);
        rsp[502] = (uint8_t)(hw->writeCounter >> 8);
        rsp[503] = (uint8_t)(hw->writeCounter & 0xffu);
        rsp[508] = (uint8_t)(hw->rspResult >> 8);
        rsp[509] = (uint8_t)(hw->rspResult & 0xffu);
        rsp[510] = (uint8_t)(hw->rspType >> 8);
        rsp[511] = (uint8_t)(hw->rspType & 0xffu);
        *scsiStatus = hw->scsiInStatus;
        return 0;
    }
    assert(0 && "unexpected SCSI CDB issued to RPMB!");
    return -1;
}

static void test_qtee_rpmb_readonly_attestation(void) {
    MockQteeHw hw;
    memset(&hw, 0, sizeof(hw));
    for (unsigned i = 0; i < 16u; ++i) hw.chipId[i] = (uint8_t)(i + 1u);
    hw.chipIdLen = 16u;
    hw.chipOk = 1;
    hw.relWrSecC = 64u;
    hw.writeCounter = 12145u;
    hw.rspType = MINIMAL_SEP_RPMB_RSP_READ_WC;
    hw.rspResult = MINIMAL_SEP_RPMB_RES_OK;

    MinimalSepQteeOps ops = {
        .ctx = &hw,
        .readChipId = mock_read_chip,
        .qteeShmCheck = mock_qtee_shm,
        .ufsQueryDesc = mock_ufs_desc,
        .ufsRpmbScsi = mock_ufs_rpmb_scsi
    };

    uint8_t key1[32], key2[32], platKey[32];
    MinimalSepQteeAttestReport rep;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key1, &rep) == kMinimalSepStatusSuccess);
    assert(rep.devLen == 0x40u && rep.unitLen == 0x23u && rep.relWrSecC == 64u);
    assert(rep.writeCounter == 12145u && rep.nonceMatched == 1u && rep.macNonZero == 1u);
    assert(hw.outCalls == 1u && hw.inCalls == 1u);

    /* Root key MUST remain bit-for-bit stable when RPMB write counter increments! */
    hw.writeCounter = 12199u;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusSuccess);
    assert(rep.writeCounter == 12199u);
    assert(memcmp(key1, key2, 32u) == 0);

    /* Platform-identity root key is distinct from QTEE/RPMB root key and deterministic. */
    assert(minimal_sep_derive_platform_root_key(hw.chipId, hw.chipIdLen, platKey) == kMinimalSepStatusSuccess);
    assert(memcmp(platKey, key1, 32u) != 0);
    uint8_t zeros[16] = {0};
    assert(minimal_sep_derive_platform_root_key(zeros, 16u, platKey) == kMinimalSepStatusNotFound);

    /* Fail-closed checks: SCM error, bad rspType, bad rspResult, nonce mismatch, zero MAC, geo[23]==0 */
    hw.scmX0 = -4;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusNotFound);
    hw.scmX0 = 0;

    hw.rspType = 0x0300u;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusNotFound);
    hw.rspType = MINIMAL_SEP_RPMB_RSP_READ_WC;

    hw.rspResult = 0x0007u; /* auth key not programmed */
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusNotFound);
    hw.rspResult = MINIMAL_SEP_RPMB_RES_OK;

    hw.corruptNonce = 1;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusNotFound);
    hw.corruptNonce = 0;

    hw.zeroMac = 1;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusNotFound);
    hw.zeroMac = 0;

    hw.relWrSecC = 0u;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusNotFound);
    hw.relWrSecC = 64u;

    hw.chipOk = 0;
    assert(minimal_sep_qtee_rpmb_attest(&ops, key2, &rep) == kMinimalSepStatusNotFound);
}

int main(void) {
    test_qtee_and_platform_fail_closed_without_hooks();
    test_audit_only_mode_fail_closed();
    test_keybag3_lockout_rotation_and_sealing();
    test_pbkdf2_sha512_od_verifier_and_sync_core();
    test_qtee_rpmb_readonly_attestation();
    printf("minimal_sep_host: all passed\n");
    return 0;
}
