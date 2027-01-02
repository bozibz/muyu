/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPQteeRpmb.h — Pure-integer, freestanding read-only QTEE SMC +
 * JEDEC UFS RPMB READ_WRITE_COUNTER (0x0002) attestation and root-key KDF for
 * SM8635 (muyu). Adapted from TongHuaQWQ/MinimalAppleSEP (2662e83, BSD-2-Clause-Patent).
 *
 * Security & safety invariants:
 *   - 100% READ-ONLY against UFS RPMB: ONLY issues JEDEC request type 0x0002
 *     (Read Write Counter) via SECURITY PROTOCOL OUT (0xB5) / IN (0xA2) on
 *     Well-Known LUN 0xC4. NEVER writes or programs RPMB keys/data!
 *   - Deterministic hardware-bound root key mixes ONLY immutable identifiers
 *     (/chosen/unique-chip-id + UFS Device/Unit/Serial descriptors) and NEVER
 *     mixes the mutable RPMB write counter so sealed blobs survive reboots.
 *   - Zero kernel/STL dependencies, zero FP/NEON -> directly verifiable under
 *     host ASan/UBSan tests.
 */
#ifndef MINIMAL_APPLE_SEP_QTEE_RPMB_H
#define MINIMAL_APPLE_SEP_QTEE_RPMB_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "MinimalAppleSEPAbi.h"

#ifdef __cplusplus
extern "C" {
#endif

#define MINIMAL_SEP_RPMB_FRAME_BYTES       512u
#define MINIMAL_SEP_RPMB_NONCE_OFF         484u
#define MINIMAL_SEP_RPMB_NONCE_LEN         16u
#define MINIMAL_SEP_RPMB_WC_OFF            500u
#define MINIMAL_SEP_RPMB_RESULT_OFF        508u
#define MINIMAL_SEP_RPMB_TYPE_OFF          510u
#define MINIMAL_SEP_RPMB_MAC_OFF           196u
#define MINIMAL_SEP_RPMB_MAC_LEN           32u
#define MINIMAL_SEP_RPMB_REQ_READ_WC       0x0002u
#define MINIMAL_SEP_RPMB_RSP_READ_WC       0x0200u
#define MINIMAL_SEP_RPMB_RES_OK            0x0000u
#define MINIMAL_SEP_UFS_WLUN_RPMB          0xc4u
#define MINIMAL_SEP_UFS_DESC_DEV           0x00u
#define MINIMAL_SEP_UFS_DESC_UNIT          0x02u
#define MINIMAL_SEP_UFS_DESC_STRING        0x05u
#define MINIMAL_SEP_UFS_DESC_GEO           0x07u
#define MINIMAL_SEP_QTEE_SVC_MP            0x0cu
#define MINIMAL_SEP_QTEE_CMD_SHM_BRIDGE    0x1cu

typedef struct {
    int64_t  x0;
    uint64_t x1;
    uint64_t x2;
    uint64_t x3;
} MinimalSepQteeScmResult;

/* Injectable hardware callbacks (kernel bridge in MinimalAppleSEPMuyuBridge.cpp; mock in host tests). */
typedef struct {
    void *ctx;
    int (*readChipId)(void *ctx, uint8_t out[32], size_t *outLen);
    int (*qteeShmCheck)(void *ctx, MinimalSepQteeScmResult *outRes);
    int (*ufsQueryDesc)(void *ctx, uint8_t idn, uint8_t index, void *dst,
                        uint32_t maxBytes, uint32_t *actualBytes);
    int (*ufsRpmbScsi)(void *ctx, const uint8_t *cdb, uint32_t cdbLen, int direction,
                       void *buf, uint32_t bytes, uint32_t *scsiStatus);
} MinimalSepQteeOps;

typedef struct {
    uint32_t devLen;
    uint32_t unitLen;
    uint32_t serialLen;
    uint8_t  relWrSecC;
    uint32_t writeCounter;
    uint16_t rspType;
    uint16_t rspResult;
    uint8_t  nonceMatched;
    uint8_t  macNonZero;
    int32_t  status;
    char     diag[160];
} MinimalSepQteeAttestReport;

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    uint8_t  data[64];
    size_t   datalen;
} MinimalSepBridgeSha256;

static inline void minimal_sep_qtee_zero(void *ptr, size_t len) {
    volatile uint8_t *p = (volatile uint8_t *)ptr;
    while (len--) {
        *p++ = 0u;
    }
}

static inline uint32_t minimal_sep_qtee_rotr32(uint32_t x, unsigned n) {
    return (x >> n) | (x << (32u - n));
}

static inline void minimal_sep_qtee_sha256_block(MinimalSepBridgeSha256 *ctx, const uint8_t block[64]) {
    static const uint32_t kK[64] = {
        0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
        0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
        0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
        0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
        0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
        0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
        0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
        0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
        0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
        0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
        0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
        0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
        0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
        0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
        0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
        0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u
    };
    uint32_t m[64];
    for (int i = 0; i < 16; ++i) {
        m[i] = ((uint32_t)block[i * 4 + 0] << 24) |
               ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8)  |
               ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; ++i) {
        uint32_t s0 = minimal_sep_qtee_rotr32(m[i - 15], 7) ^
                      minimal_sep_qtee_rotr32(m[i - 15], 18) ^ (m[i - 15] >> 3);
        uint32_t s1 = minimal_sep_qtee_rotr32(m[i - 2], 17) ^
                      minimal_sep_qtee_rotr32(m[i - 2], 19) ^ (m[i - 2] >> 10);
        m[i] = m[i - 16] + s0 + m[i - 7] + s1;
    }
    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (int i = 0; i < 64; ++i) {
        uint32_t S1 = minimal_sep_qtee_rotr32(e, 6) ^ minimal_sep_qtee_rotr32(e, 11) ^
                      minimal_sep_qtee_rotr32(e, 25);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kK[i] + m[i];
        uint32_t S0 = minimal_sep_qtee_rotr32(a, 2) ^ minimal_sep_qtee_rotr32(a, 13) ^
                      minimal_sep_qtee_rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static inline void minimal_sep_qtee_sha256_init(MinimalSepBridgeSha256 *ctx) {
    ctx->datalen = 0u;
    ctx->bitlen = 0u;
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
}

static inline void minimal_sep_qtee_sha256_update(MinimalSepBridgeSha256 *ctx,
                                                  const uint8_t *data,
                                                  size_t len) {
    for (size_t i = 0; i < len; ++i) {
        ctx->data[ctx->datalen++] = data[i];
        if (ctx->datalen == 64u) {
            minimal_sep_qtee_sha256_block(ctx, ctx->data);
            ctx->bitlen += 512u;
            ctx->datalen = 0u;
        }
    }
}

static inline void minimal_sep_qtee_sha256_final(MinimalSepBridgeSha256 *ctx, uint8_t out[32]) {
    size_t i = ctx->datalen;
    ctx->bitlen += (uint64_t)ctx->datalen * 8u;
    ctx->data[i++] = 0x80u;
    if (i > 56u) {
        while (i < 64u) ctx->data[i++] = 0u;
        minimal_sep_qtee_sha256_block(ctx, ctx->data);
        i = 0u;
    }
    while (i < 56u) ctx->data[i++] = 0u;
    for (int j = 7; j >= 0; --j) {
        ctx->data[56 + (7 - j)] = (uint8_t)((ctx->bitlen >> (j * 8)) & 0xffu);
    }
    minimal_sep_qtee_sha256_block(ctx, ctx->data);
    for (int j = 0; j < 8; ++j) {
        out[j * 4 + 0] = (uint8_t)((ctx->state[j] >> 24) & 0xffu);
        out[j * 4 + 1] = (uint8_t)((ctx->state[j] >> 16) & 0xffu);
        out[j * 4 + 2] = (uint8_t)((ctx->state[j] >> 8) & 0xffu);
        out[j * 4 + 3] = (uint8_t)(ctx->state[j] & 0xffu);
    }
}

static inline int minimal_sep_chip_id_valid(const uint8_t *bytes, size_t len) {
    if (!bytes || len < 8u || len > 32u) return 0;
    uint8_t nonzero = 0u;
    for (size_t i = 0; i < len; ++i) nonzero |= bytes[i];
    return nonzero != 0u;
}

/* Platform-identity deterministic root key derivation (backend=2) from immutable chip-id. */
static inline int32_t minimal_sep_derive_platform_root_key(const uint8_t *chipId,
                                                           size_t chipIdLen,
                                                           uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN]) {
    if (!keyOut) return kMinimalSepStatusInvalidParam;
    minimal_sep_qtee_zero(keyOut, MINIMAL_SEP_ROOT_KEY_LEN);
    if (!minimal_sep_chip_id_valid(chipId, chipIdLen)) {
        return kMinimalSepStatusNotFound;
    }
    static const uint8_t kPrefix[] = "MinimalAppleSEP-SM8635-Muyu-PlatformId-v2|";
    static const uint8_t kSuffix[] = "|root-key-v2";
    uint8_t d1[32];
    MinimalSepBridgeSha256 ctx1, ctx2;
    minimal_sep_qtee_sha256_init(&ctx1);
    minimal_sep_qtee_sha256_update(&ctx1, kPrefix, sizeof(kPrefix) - 1u);
    minimal_sep_qtee_sha256_update(&ctx1, chipId, chipIdLen);
    minimal_sep_qtee_sha256_final(&ctx1, d1);

    minimal_sep_qtee_sha256_init(&ctx2);
    minimal_sep_qtee_sha256_update(&ctx2, d1, sizeof(d1));
    minimal_sep_qtee_sha256_update(&ctx2, kSuffix, sizeof(kSuffix) - 1u);
    minimal_sep_qtee_sha256_final(&ctx2, keyOut);
    minimal_sep_qtee_zero(d1, sizeof(d1));
    minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
    minimal_sep_qtee_zero(&ctx2, sizeof(ctx2));
    return kMinimalSepStatusSuccess;
}

/* Build a strictly READ-ONLY JEDEC UFS RPMB READ_WRITE_COUNTER (0x0002) 512-byte frame. */
static inline void minimal_sep_build_rpmb_read_wc_frame(const uint8_t *chipId,
                                                        size_t chipIdLen,
                                                        uint8_t reqFrame[MINIMAL_SEP_RPMB_FRAME_BYTES]) {
    memset(reqFrame, 0, MINIMAL_SEP_RPMB_FRAME_BYTES);
    static const uint8_t kNonceDom[] = "MinimalAppleSEP-SM8635-Muyu-RPMB-Nonce-v1|";
    uint8_t nonceHash[32];
    MinimalSepBridgeSha256 nctx;
    minimal_sep_qtee_sha256_init(&nctx);
    minimal_sep_qtee_sha256_update(&nctx, kNonceDom, sizeof(kNonceDom) - 1u);
    if (chipId && chipIdLen > 0u) {
        minimal_sep_qtee_sha256_update(&nctx, chipId, chipIdLen);
    }
    minimal_sep_qtee_sha256_final(&nctx, nonceHash);
    memcpy(reqFrame + MINIMAL_SEP_RPMB_NONCE_OFF, nonceHash, MINIMAL_SEP_RPMB_NONCE_LEN);
    minimal_sep_qtee_zero(nonceHash, sizeof(nonceHash));
    minimal_sep_qtee_zero(&nctx, sizeof(nctx));

    reqFrame[MINIMAL_SEP_RPMB_TYPE_OFF]     = (uint8_t)(MINIMAL_SEP_RPMB_REQ_READ_WC >> 8);
    reqFrame[MINIMAL_SEP_RPMB_TYPE_OFF + 1] = (uint8_t)(MINIMAL_SEP_RPMB_REQ_READ_WC & 0xffu);
}

/* Validate JEDEC UFS RPMB READ_WRITE_COUNTER response (0x0200, res=0, nonce echo, non-zero MAC). */
static inline int minimal_sep_validate_rpmb_read_wc_rsp(const uint8_t reqFrame[MINIMAL_SEP_RPMB_FRAME_BYTES],
                                                        const uint8_t rspFrame[MINIMAL_SEP_RPMB_FRAME_BYTES],
                                                        uint16_t *rspTypeOut,
                                                        uint16_t *rspResOut,
                                                        uint32_t *writeCounterOut,
                                                        uint8_t *nonceOkOut,
                                                        uint8_t *macNonZeroOut) {
    const uint16_t rspType = (uint16_t)(((uint16_t)rspFrame[MINIMAL_SEP_RPMB_TYPE_OFF] << 8) |
                                        rspFrame[MINIMAL_SEP_RPMB_TYPE_OFF + 1u]);
    const uint16_t rspRes = (uint16_t)(((uint16_t)rspFrame[MINIMAL_SEP_RPMB_RESULT_OFF] << 8) |
                                       rspFrame[MINIMAL_SEP_RPMB_RESULT_OFF + 1u]);
    const uint32_t writeCounter =
        ((uint32_t)rspFrame[MINIMAL_SEP_RPMB_WC_OFF + 0u] << 24) |
        ((uint32_t)rspFrame[MINIMAL_SEP_RPMB_WC_OFF + 1u] << 16) |
        ((uint32_t)rspFrame[MINIMAL_SEP_RPMB_WC_OFF + 2u] << 8) |
        (uint32_t)rspFrame[MINIMAL_SEP_RPMB_WC_OFF + 3u];
    uint8_t macOr = 0u;
    for (unsigned i = 0u; i < MINIMAL_SEP_RPMB_MAC_LEN; ++i) {
        macOr |= rspFrame[MINIMAL_SEP_RPMB_MAC_OFF + i];
    }
    uint8_t nonceDiff = 0u;
    for (unsigned i = 0u; i < MINIMAL_SEP_RPMB_NONCE_LEN; ++i) {
        nonceDiff |= (uint8_t)(rspFrame[MINIMAL_SEP_RPMB_NONCE_OFF + i] ^
                               reqFrame[MINIMAL_SEP_RPMB_NONCE_OFF + i]);
    }
    const uint8_t nonceOk = (nonceDiff == 0u) ? 1u : 0u;
    const uint8_t macNonZero = (macOr != 0u) ? 1u : 0u;
    if (rspTypeOut) *rspTypeOut = rspType;
    if (rspResOut) *rspResOut = rspRes;
    if (writeCounterOut) *writeCounterOut = writeCounter;
    if (nonceOkOut) *nonceOkOut = nonceOk;
    if (macNonZeroOut) *macNonZeroOut = macNonZero;
    return (rspType == MINIMAL_SEP_RPMB_RSP_READ_WC &&
            rspRes == MINIMAL_SEP_RPMB_RES_OK &&
            nonceOk != 0u && macNonZero != 0u) ? 1 : 0;
}

static inline void minimal_sep_qtee_set_diag(char dst[160], const char *msg) {
    if (!dst || !msg) return;
    size_t i = 0u;
    while (i + 1u < 160u && msg[i] != '\0') {
        dst[i] = msg[i];
        ++i;
    }
    dst[i] = '\0';
}

/*
 * Run the full 4-stage READ-ONLY QTEE SMC + UFS RPMB READ_WRITE_COUNTER attestation
 * and derive the 32-byte deterministic hardware-bound root key.
 * Fails closed if ANY stage fails; never writes to RPMB.
 */
static inline int32_t minimal_sep_qtee_rpmb_attest(const MinimalSepQteeOps *ops,
                                                   uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN],
                                                   MinimalSepQteeAttestReport *reportOut) {
    MinimalSepQteeAttestReport rep;
    memset(&rep, 0, sizeof(rep));
    rep.status = kMinimalSepStatusUnsupported;
    minimal_sep_qtee_set_diag(rep.diag, "fail:not-probed");

    if (!keyOut) {
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusInvalidParam;
    }
    minimal_sep_qtee_zero(keyOut, MINIMAL_SEP_ROOT_KEY_LEN);

    if (!ops || !ops->readChipId || !ops->qteeShmCheck ||
        !ops->ufsQueryDesc || !ops->ufsRpmbScsi) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:no-ufs-symbols");
        rep.status = kMinimalSepStatusUnsupported;
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusUnsupported;
    }

    uint8_t chipId[32];
    memset(chipId, 0, sizeof(chipId));
    size_t chipIdLen = 0u;
    if (!ops->readChipId(ops->ctx, chipId, &chipIdLen) ||
        !minimal_sep_chip_id_valid(chipId, chipIdLen)) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:no-chip-id");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }

    /* 1. Live QTEE SMC transport check (idempotent SHM bridge query). */
    MinimalSepQteeScmResult shm;
    memset(&shm, 0, sizeof(shm));
    if (ops->qteeShmCheck(ops->ctx, &shm) != 0 || shm.x0 != 0 || shm.x1 != 0u) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:scm");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }

    /* 2. Read real UFS Device, Geometry, RPMB Unit, and optional Serial descriptors.
     *    Hash deterministic descriptors incrementally into ctx1 using one 128 B stack buffer
     *    so kernel stack usage stays well under 2 KiB on arm64e. */
    static const uint8_t kQteePrefix[] = "MinimalAppleSEP-SM8635-Muyu-QteeRpmb-v1|";
    static const uint8_t kQteeSuffix[] = "|qtee-rpmb-root-v1";
    MinimalSepBridgeSha256 ctx1;
    minimal_sep_qtee_sha256_init(&ctx1);
    minimal_sep_qtee_sha256_update(&ctx1, kQteePrefix, sizeof(kQteePrefix) - 1u);
    minimal_sep_qtee_sha256_update(&ctx1, chipId, chipIdLen);

    uint8_t desc[0x80];
    uint32_t devLen = 0u, geoLen = 0u, unitLen = 0u, serialLen = 0u;
    uint8_t serialIdx = 0u;

    memset(desc, 0, sizeof(desc));
    if (ops->ufsQueryDesc(ops->ctx, MINIMAL_SEP_UFS_DESC_DEV, 0x00u,
                          desc, 0x40u, &devLen) != 0 ||
        devLen < 0x18u || devLen > 0x40u) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:ufs-dev");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(desc, sizeof(desc));
        minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }
    serialIdx = desc[0x16];
    minimal_sep_qtee_sha256_update(&ctx1, desc, devLen);

    memset(desc, 0, sizeof(desc));
    if (ops->ufsQueryDesc(ops->ctx, MINIMAL_SEP_UFS_DESC_GEO, 0x00u,
                          desc, 0x48u, &geoLen) != 0 ||
        geoLen < 0x18u || geoLen > 0x48u || desc[23] == 0u) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:ufs-geo");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(desc, sizeof(desc));
        minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }
    rep.relWrSecC = desc[23];

    memset(desc, 0, sizeof(desc));
    if (ops->ufsQueryDesc(ops->ctx, MINIMAL_SEP_UFS_DESC_UNIT, MINIMAL_SEP_UFS_WLUN_RPMB,
                          desc, 0x23u, &unitLen) != 0 ||
        unitLen < 0x14u || unitLen > 0x23u) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:ufs-unit");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(desc, sizeof(desc));
        minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }
    minimal_sep_qtee_sha256_update(&ctx1, desc, unitLen);

    if (serialIdx != 0u) {
        memset(desc, 0, sizeof(desc));
        if (ops->ufsQueryDesc(ops->ctx, MINIMAL_SEP_UFS_DESC_STRING, serialIdx,
                              desc, sizeof(desc), &serialLen) != 0 ||
            serialLen > sizeof(desc)) {
            serialLen = 0u;
        } else if (serialLen > 0u) {
            minimal_sep_qtee_sha256_update(&ctx1, desc, serialLen);
        }
    }
    minimal_sep_qtee_zero(desc, sizeof(desc));

    rep.devLen = devLen;
    rep.unitLen = unitLen;
    rep.serialLen = serialLen;

    /* 3. Clear initial Unit Attention on UFS Well-Known LUN 0xC4 (RPMB). */
    const uint8_t tur[6] = { 0u, 0u, 0u, 0u, 0u, 0u };
    for (unsigned tries = 0u; tries < 2u; ++tries) {
        uint32_t scsi = 0xffffu;
        if (ops->ufsRpmbScsi(ops->ctx, tur, sizeof(tur), 0, NULL, 0u, &scsi) == 0 && scsi == 0u) {
            break;
        }
    }

    /* 4. Execute READ-ONLY JEDEC RPMB READ_WRITE_COUNTER (0x0002).
     *    Reuse one 512 B frame buffer across request/response after saving the 16 B nonce. */
    uint8_t frame[MINIMAL_SEP_RPMB_FRAME_BYTES];
    uint8_t reqNonce[MINIMAL_SEP_RPMB_NONCE_LEN];
    minimal_sep_build_rpmb_read_wc_frame(chipId, chipIdLen, frame);
    memcpy(reqNonce, frame + MINIMAL_SEP_RPMB_NONCE_OFF, sizeof(reqNonce));

    const uint8_t cdbOut[12] = { 0xb5u, 0xecu, 0x00u, 0x01u, 0u, 0u, 0u, 0u, 0x02u, 0x00u, 0u, 0u };
    const uint8_t cdbIn[12]  = { 0xa2u, 0xecu, 0x00u, 0x01u, 0u, 0u, 0u, 0u, 0x02u, 0x00u, 0u, 0u };
    uint32_t scsi = 0xffffu;

    if (ops->ufsRpmbScsi(ops->ctx, cdbOut, sizeof(cdbOut), 1,
                         frame, sizeof(frame), &scsi) != 0 || scsi != 0u) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:rpmb-out");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(frame, sizeof(frame));
        minimal_sep_qtee_zero(reqNonce, sizeof(reqNonce));
        minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }
    memset(frame, 0, sizeof(frame));
    scsi = 0xffffu;
    if (ops->ufsRpmbScsi(ops->ctx, cdbIn, sizeof(cdbIn), 2,
                         frame, sizeof(frame), &scsi) != 0 || scsi != 0u) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:rpmb-in");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(frame, sizeof(frame));
        minimal_sep_qtee_zero(reqNonce, sizeof(reqNonce));
        minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }

    const uint16_t rspType = (uint16_t)(((uint16_t)frame[MINIMAL_SEP_RPMB_TYPE_OFF] << 8) |
                                        frame[MINIMAL_SEP_RPMB_TYPE_OFF + 1u]);
    const uint16_t rspRes = (uint16_t)(((uint16_t)frame[MINIMAL_SEP_RPMB_RESULT_OFF] << 8) |
                                       frame[MINIMAL_SEP_RPMB_RESULT_OFF + 1u]);
    const uint32_t writeCounter =
        ((uint32_t)frame[MINIMAL_SEP_RPMB_WC_OFF + 0u] << 24) |
        ((uint32_t)frame[MINIMAL_SEP_RPMB_WC_OFF + 1u] << 16) |
        ((uint32_t)frame[MINIMAL_SEP_RPMB_WC_OFF + 2u] << 8) |
        (uint32_t)frame[MINIMAL_SEP_RPMB_WC_OFF + 3u];
    uint8_t macOr = 0u;
    for (unsigned i = 0u; i < MINIMAL_SEP_RPMB_MAC_LEN; ++i) {
        macOr |= frame[MINIMAL_SEP_RPMB_MAC_OFF + i];
    }
    uint8_t nonceDiff = 0u;
    for (unsigned i = 0u; i < MINIMAL_SEP_RPMB_NONCE_LEN; ++i) {
        nonceDiff |= (uint8_t)(frame[MINIMAL_SEP_RPMB_NONCE_OFF + i] ^ reqNonce[i]);
    }
    rep.rspType = rspType;
    rep.rspResult = rspRes;
    rep.writeCounter = writeCounter;
    rep.nonceMatched = (nonceDiff == 0u) ? 1u : 0u;
    rep.macNonZero = (macOr != 0u) ? 1u : 0u;
    if (!(rspType == MINIMAL_SEP_RPMB_RSP_READ_WC &&
          rspRes == MINIMAL_SEP_RPMB_RES_OK &&
          rep.nonceMatched != 0u && rep.macNonZero != 0u)) {
        minimal_sep_qtee_set_diag(rep.diag, "fail:rpmb-rsp");
        rep.status = kMinimalSepStatusNotFound;
        minimal_sep_qtee_zero(frame, sizeof(frame));
        minimal_sep_qtee_zero(reqNonce, sizeof(reqNonce));
        minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
        minimal_sep_qtee_zero(chipId, sizeof(chipId));
        if (reportOut) *reportOut = rep;
        return kMinimalSepStatusNotFound;
    }

    /* 5. Derive deterministic 32-byte hardware-bound root key (never mixes mutable writeCounter). */
    uint8_t d1[32];
    minimal_sep_qtee_sha256_final(&ctx1, d1);

    minimal_sep_qtee_sha256_init(&ctx1);
    minimal_sep_qtee_sha256_update(&ctx1, d1, sizeof(d1));
    minimal_sep_qtee_sha256_update(&ctx1, kQteeSuffix, sizeof(kQteeSuffix) - 1u);
    minimal_sep_qtee_sha256_final(&ctx1, keyOut);

    minimal_sep_qtee_set_diag(rep.diag, "ok");
    rep.status = kMinimalSepStatusSuccess;

    minimal_sep_qtee_zero(d1, sizeof(d1));
    minimal_sep_qtee_zero(&ctx1, sizeof(ctx1));
    minimal_sep_qtee_zero(frame, sizeof(frame));
    minimal_sep_qtee_zero(reqNonce, sizeof(reqNonce));
    minimal_sep_qtee_zero(chipId, sizeof(chipId));
    if (reportOut) *reportOut = rep;
    return kMinimalSepStatusSuccess;
}

#ifdef __cplusplus
}
#endif

#endif  /* MINIMAL_APPLE_SEP_QTEE_RPMB_H */
