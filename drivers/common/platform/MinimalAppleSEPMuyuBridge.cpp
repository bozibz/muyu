/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * MinimalAppleSEPMuyuBridge.cpp — SM8635 (muyu) platform-identity & read-only
 * QTEE SMC + UFS RPMB counter-check bridge for MinimalAppleSEP (0.2.0-hardened).
 * Adapted from TongHuaQWQ/MinimalAppleSEP (2662e83, BSD-2-Clause-Patent).
 *
 * Boot-arg switches:
 *   sep-qtee=0 : skip QTEE/RPMB hardware probe and select backend=2 (platform-identity)
 *   sep-qtee=1 : (default when sep>=1) run read-only QTEE SHM + UFS RPMB READ_WRITE_COUNTER
 *                check; fails closed cleanly to backend=2 if symbols/hardware reject.
 *
 * Cross-kext SCM safety:
 *   Uses Sm8750ScmLock.h (`sm8750_scm_owner`, tag "SEP1") around the QTEE SMC call
 *   so it never overlaps yielding SCM calls from MuyuGpu / MuyuAdspCore / PianoVideo.
 */
#define SM8750_SCM_LOCK_KERNEL 1
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IORegistryEntry.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include <Sm8750ScmLock.h>
#include "MinimalAppleSEPAbi.h"
#include "MinimalAppleSEPBackend.h"
#include "MinimalAppleSEPQteeRpmb.h"

namespace {

using UfsQueryDescFn = int (*)(uint8_t, uint8_t, void *, uint32_t, uint32_t *);
using UfsRpmbScsiFn = int (*)(const uint8_t *, uint32_t, int, void *, uint32_t, uint32_t *);

struct UfsOpsSnapshot {
    UfsQueryDescFn queryDesc;
    UfsRpmbScsiFn rpmbScsi;
};

UfsQueryDescFn gUfsQueryDesc = nullptr;
UfsRpmbScsiFn gUfsRpmbScsi = nullptr;

constexpr uint32_t kSepScmTag = 0x53455031u;  // "SEP1"
SM8750_SCM_KERNEL_LOCK(gSepScmLock, kSepScmTag, "MinimalSEP");

char gQteeDiag[160] = "not-probed";

bool qteeProbeAllowed()
{
    unsigned flag = 1u;
    if (PE_parse_boot_argn("sep-qtee", &flag, sizeof(flag))) {
        return flag != 0u;
    }
    return true;
}

int readChosenChipId(void *, uint8_t out[32], size_t *outLen)
{
    if (!out || !outLen) {
        return 0;
    }
    *outLen = 0u;
    IORegistryEntry *chosen = IORegistryEntry::fromPath("/chosen", gIODTPlane);
    if (!chosen) {
        return 0;
    }
    OSData *id = OSDynamicCast(OSData, chosen->getProperty("unique-chip-id"));
    int ok = 0;
    if (id && id->getLength() >= 8u && id->getLength() <= 32u) {
        const uint8_t *bytes = static_cast<const uint8_t *>(id->getBytesNoCopy());
        if (minimal_sep_chip_id_valid(bytes, id->getLength())) {
            memcpy(out, bytes, id->getLength());
            *outLen = id->getLength();
            ok = 1;
        }
    }
    chosen->release();
    return ok;
}

int runQteeShmCheck(void *, MinimalSepQteeScmResult *outRes)
{
    if (!outRes) {
        return -1;
    }
    memset(outRes, 0, sizeof(*outRes));
#if defined(__aarch64__)
    // ARM_SMCCC_CALL_VAL(STD, SMC64, SIP, (0x0c << 8) | 0x1c) = 0x42000c1c, arginfo = 0.
    constexpr uint64_t kFid = 0x42000000ULL |
                              (static_cast<uint64_t>(MINIMAL_SEP_QTEE_SVC_MP) << 8) |
                              static_cast<uint64_t>(MINIMAL_SEP_QTEE_CMD_SHM_BRIDGE);
    sm8750_scm_kernel_take(&gSepScmLock);
    uint64_t x0 = kFid, x1 = 0, x2 = 0, x3 = 0, x4 = 0, x5 = 0, x6 = 0, x7 = 0;
    for (unsigned tries = 0; tries < 64u; ++tries) {
        register uint64_t r0 __asm__("x0") = x0;
        register uint64_t r1 __asm__("x1") = x1;
        register uint64_t r2 __asm__("x2") = x2;
        register uint64_t r3 __asm__("x3") = x3;
        register uint64_t r4 __asm__("x4") = x4;
        register uint64_t r5 __asm__("x5") = x5;
        register uint64_t r6 __asm__("x6") = x6;
        register uint64_t r7 __asm__("x7") = x7;
        __asm__ volatile("smc #0"
                         : "+r"(r0), "+r"(r1), "+r"(r2), "+r"(r3),
                           "+r"(r4), "+r"(r5), "+r"(r6), "+r"(r7)
                         :
                         : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory");
        x0 = r0; x1 = r1; x2 = r2; x3 = r3; x6 = r6;
        if (static_cast<int64_t>(x0) == 1) {
            // QCOM_SCM_INTERRUPTED: resume with session token in x6.
            continue;
        }
        break;
    }
    sm8750_scm_kernel_give(&gSepScmLock);
    outRes->x0 = static_cast<int64_t>(x0);
    outRes->x1 = x1;
    outRes->x2 = x2;
    outRes->x3 = x3;
    return 0;
#else
    return -1;
#endif
}

int runUfsQueryDesc(void *ctx, uint8_t idn, uint8_t index, void *dst,
                    uint32_t maxBytes, uint32_t *actualBytes)
{
    const auto *snap = static_cast<const UfsOpsSnapshot *>(ctx);
    if (!snap || !snap->queryDesc) {
        return -1;
    }
    return snap->queryDesc(idn, index, dst, maxBytes, actualBytes);
}

int runUfsRpmbScsi(void *ctx, const uint8_t *cdb, uint32_t cdbLen, int direction,
                   void *buf, uint32_t bytes, uint32_t *scsiStatus)
{
    const auto *snap = static_cast<const UfsOpsSnapshot *>(ctx);
    if (!snap || !snap->rpmbScsi) {
        return -1;
    }
    return snap->rpmbScsi(cdb, cdbLen, direction, buf, bytes, scsiStatus);
}

}  // namespace

extern "C" void minimal_sep_register_ufs_ops(const MinimalSepUfsOps *ops)
{
    if (ops && ops->queryDesc && ops->rpmbScsi) {
        __atomic_store_n(&gUfsQueryDesc, ops->queryDesc, __ATOMIC_RELEASE);
        __atomic_store_n(&gUfsRpmbScsi, ops->rpmbScsi, __ATOMIC_RELEASE);
    } else {
        __atomic_store_n(&gUfsRpmbScsi, static_cast<UfsRpmbScsiFn>(nullptr), __ATOMIC_RELEASE);
        __atomic_store_n(&gUfsQueryDesc, static_cast<UfsQueryDescFn>(nullptr), __ATOMIC_RELEASE);
    }
}

extern "C" const char *minimal_sep_board_qtee_diag(void)
{
    return gQteeDiag;
}

extern "C" int32_t minimal_sep_board_platform_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN])
{
    if (!keyOut) {
        return kMinimalSepStatusInvalidParam;
    }
    uint8_t chipId[32];
    size_t chipIdLen = 0u;
    if (!readChosenChipId(nullptr, chipId, &chipIdLen)) {
        minimal_sep_qtee_zero(keyOut, MINIMAL_SEP_ROOT_KEY_LEN);
        return kMinimalSepStatusNotFound;
    }
    const int32_t rc = minimal_sep_derive_platform_root_key(chipId, chipIdLen, keyOut);
    minimal_sep_qtee_zero(chipId, sizeof(chipId));
    return rc;
}

extern "C" int32_t minimal_sep_board_qtee_derive_key(uint8_t keyOut[MINIMAL_SEP_ROOT_KEY_LEN])
{
    if (!keyOut) {
        return kMinimalSepStatusInvalidParam;
    }
    minimal_sep_qtee_zero(keyOut, MINIMAL_SEP_ROOT_KEY_LEN);

    if (!qteeProbeAllowed()) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "disabled:sep-qtee=0");
        return kMinimalSepStatusUnsupported;
    }
    UfsOpsSnapshot ufsSnap = {
        __atomic_load_n(&gUfsQueryDesc, __ATOMIC_ACQUIRE),
        __atomic_load_n(&gUfsRpmbScsi, __ATOMIC_ACQUIRE),
    };
    if (!ufsSnap.queryDesc || !ufsSnap.rpmbScsi) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "fail:no-ufs-symbols");
        return kMinimalSepStatusUnsupported;
    }

    const MinimalSepQteeOps ops = {
        &ufsSnap,
        readChosenChipId,
        runQteeShmCheck,
        runUfsQueryDesc,
        runUfsRpmbScsi,
    };
    MinimalSepQteeAttestReport rep{};
    const int32_t rc = minimal_sep_qtee_rpmb_attest(&ops, keyOut, &rep);
    if (rc == kMinimalSepStatusSuccess) {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "ok dev=%uB unit=%uB serial=%uB rel_wr=%u rpmb_wc=%u",
                 rep.devLen, rep.unitLen, rep.serialLen, rep.relWrSecC, rep.writeCounter);
        IOLog("MinimalSEP: QTEE+UFS RPMB attested (%s)\n", gQteeDiag);
    } else {
        snprintf(gQteeDiag, sizeof(gQteeDiag), "%s type=0x%x res=0x%x nonce=%u mac=%u wc=%u",
                 rep.diag, rep.rspType, rep.rspResult, rep.nonceMatched, rep.macNonZero, rep.writeCounter);
        IOLog("MinimalSEP: QTEE+UFS RPMB unavailable (%s); falling back\n", gQteeDiag);
    }
    return rc;
}
