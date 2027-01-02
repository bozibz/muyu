// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS FairPlayIOKit & platform DT fallback for SM8635 (muyu).
// Clean-room adapted from UniXNU-sheng/package/FairPlayIdentity.cpp (BSD-2-Clause-Patent).
//
// Answers by-name device-tree property misses for:
//   - serial-number (root, 10 chars zero-padded to 32 bytes; public when platform-serial=1)
//   - mlb-serial-number (root, 17 chars zero-padded to 32 bytes; public when platform-serial=1)
//   - unique-device-id (16 bytes; strictly FairPlayIOKit-only)
//   - product-id (20-byte K114cAP constant; strictly FairPlayIOKit-only)
//
// Boot arguments:
//   fp-identity=0       disables all fallback answers (default: 1)
//   platform-serial=0   restricts serial-number / mlb-serial-number to FairPlayIOKit only (default: 1)
//   fp-synthetic-seed=1 permits synthetic board seed derivation when /chosen/unique-chip-id is
//                       absent or zero (default: 0, fail closed without a unique chip id)
#ifndef MUYU_FAIRPLAY_HOST_TEST
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IORegistryEntry.h>
#include <IOKit/IOService.h>
#include <libkern/OSAtomic.h>
#include <libkern/OSKextLibPrivate.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/crypto/sha2.h>
#include <pexpert/device_tree.h>
#include <pexpert/pexpert.h>
#include "FairPlayIdentity.h"

extern "C" boolean_t preemption_enabled(void);

namespace {

OSData *volatile gAnswer[MUYU_FP_ANSWER_COUNT];

void wipeBytes(void *buf, size_t n)
{
    volatile uint8_t *p = static_cast<volatile uint8_t *>(buf);
    for (size_t i = 0; i < n; ++i) {
        p[i] = 0;
    }
}

bool bootArgFlag(const char *name, unsigned defaultVal)
{
    unsigned value = defaultVal;
    if (!PE_parse_boot_argn(name, &value, sizeof(value))) {
        value = defaultVal;
    }
    return value != 0;
}

bool enabled()
{
    static int cached = -1;
    if (cached < 0) {
        cached = bootArgFlag("fp-identity", 1u) ? 1 : 0;
    }
    return cached > 0;
}

bool platformSerialEnabled()
{
    static int cached = -1;
    if (cached < 0) {
        cached = bootArgFlag("platform-serial", 1u) ? 1 : 0;
    }
    return cached > 0;
}

bool syntheticSeedEnabled()
{
    static int cached = -1;
    if (cached < 0) {
        cached = bootArgFlag("fp-synthetic-seed", 0u) ? 1 : 0;
    }
    return cached > 0;
}

// Reads a non-zero /chosen/unique-chip-id (8..32 bytes) from the flattened device tree
// without acquiring the IORegistry lock (safe during PE_init_iokit()).
size_t readChipSeed(uint8_t out[MUYU_FP_MAX_CHIP_ID_BYTES], bool *usedSynthetic)
{
    if (usedSynthetic) {
        *usedSynthetic = false;
    }
    DTEntry chosen = nullptr;
    void const *value = nullptr;
    unsigned int size = 0;
    if (SecureDTLookupEntry(nullptr, "/chosen", &chosen) == kSuccess &&
        SecureDTGetProperty(chosen, "unique-chip-id", &value, &size) == kSuccess &&
        value && size >= MUYU_FP_MIN_CHIP_ID_BYTES) {
        const size_t copyLen = size <= MUYU_FP_MAX_CHIP_ID_BYTES ? size : MUYU_FP_MAX_CHIP_ID_BYTES;
        const uint8_t *bytes = static_cast<const uint8_t *>(value);
        if (muyu_fp_chip_id_valid(bytes, copyLen)) {
            memcpy(out, bytes, copyLen);
            return copyLen;
        }
    }
    if (!syntheticSeedEnabled()) {
        return 0;
    }
    const size_t seedLen = sizeof(kMuyuFpSyntheticSeed) - 1;
    static_assert(seedLen <= MUYU_FP_MAX_CHIP_ID_BYTES, "synthetic seed must fit seed buffer");
    memcpy(out, kMuyuFpSyntheticSeed, seedLen);
    if (usedSynthetic) {
        *usedSynthetic = true;
    }
    return seedLen;
}

// Reads /product/target-sub-type (if present) to ensure K114cAP product-id is only
// returned for K114cAP identities.
bool productIdMatchesBoard()
{
    DTEntry product = nullptr;
    void const *value = nullptr;
    unsigned int size = 0;
    if (SecureDTLookupEntry(nullptr, "/product", &product) != kSuccess ||
        SecureDTGetProperty(product, "target-sub-type", &value, &size) != kSuccess ||
        !value || size == 0) {
        return muyu_fp_product_id_allowed(nullptr);
    }
    char subType[32];
    const size_t copyLen = size < sizeof(subType) ? size : (sizeof(subType) - 1);
    memcpy(subType, value, copyLen);
    subType[copyLen] = '\0';
    return muyu_fp_product_id_allowed(subType);
}

// Created once and retained for the lifetime of the system: getProperty() returns a borrowed object.
OSData *answer(enum muyu_fp_answer kind)
{
    if (kind <= MUYU_FP_NONE || kind >= MUYU_FP_ANSWER_COUNT) {
        return nullptr;
    }
    if (OSData *ready = __atomic_load_n(&gAnswer[kind], __ATOMIC_ACQUIRE)) {
        return ready;
    }
    if (kind == MUYU_FP_PRODUCT_ID) {
        if (!productIdMatchesBoard()) {
            return nullptr;
        }
        OSData *made = OSData::withBytes(kMuyuFpProductIdK114cAP, sizeof(kMuyuFpProductIdK114cAP));
        if (made && !OSCompareAndSwapPtr(nullptr, made, (void *volatile *)&gAnswer[kind])) {
            made->release();
        }
        return __atomic_load_n(&gAnswer[kind], __ATOMIC_ACQUIRE);
    }

    size_t labelLen = 0;
    const char *label = muyu_fp_label_for(kind, &labelLen);
    if (!label || !labelLen) {
        return nullptr;
    }

    uint8_t seed[MUYU_FP_MAX_CHIP_ID_BYTES];
    bool usedSynthetic = false;
    const size_t seedLen = readChipSeed(seed, &usedSynthetic);
    if (!seedLen) {
        return nullptr;
    }
    (void)usedSynthetic;

    uint8_t digest[SHA256_DIGEST_LENGTH];
    SHA256_CTX ctx;
    SHA256_Init(&ctx);
    SHA256_Update(&ctx, label, labelLen);
    SHA256_Update(&ctx, seed, seedLen);
    SHA256_Final(digest, &ctx);
    wipeBytes(seed, sizeof(seed));

    uint8_t value[MUYU_FP_SERIAL_BYTES];
    const unsigned length = muyu_fp_value_length(kind);
    if (kind == MUYU_FP_SERIAL) {
        muyu_fp_serial_from_digest(digest, value);
    } else if (kind == MUYU_FP_MLB) {
        muyu_fp_mlb_from_digest(digest, value);
    } else {
        muyu_fp_device_id_from_digest(digest, value);
    }
    wipeBytes(digest, sizeof(digest));

    OSData *made = OSData::withBytes(value, length);
    wipeBytes(value, sizeof(value));
    if (!made) {
        return nullptr;
    }
    if (!OSCompareAndSwapPtr(nullptr, made, (void *volatile *)&gAnswer[kind])) {
        made->release();
    }
    return __atomic_load_n(&gAnswer[kind], __ATOMIC_ACQUIRE);
}

}  // namespace

// Publish root serial-number and mlb-serial-number once during late board boot using
// OSSymbol lookup so getProperty(const char *) interception cannot mask an absent property.
// unique-device-id and product-id remain strictly FairPlayIOKit-only.
extern "C" void muyu_fp_publish_platform_properties(void)
{
    if (!enabled() || !platformSerialEnabled()) {
        return;
    }
    IOPlatformExpert *root = IOService::getPlatform();
    if (!root) {
        return;
    }
    if (const OSSymbol *serialSym = OSSymbol::withCString("serial-number")) {
        if (!root->getProperty(serialSym)) {
            if (OSData *propData = answer(MUYU_FP_SERIAL)) {
                root->setProperty(serialSym, propData);
            }
        }
        serialSym->release();
    }
    if (const OSSymbol *mlbSym = OSSymbol::withCString("mlb-serial-number")) {
        if (!root->getProperty(mlbSym)) {
            if (OSData *mlb = answer(MUYU_FP_MLB)) {
                root->setProperty(mlbSym, mlb);
            }
        }
        mlbSym->release();
    }
}

extern "C" OSObject *unixnu_dt_property_fallback(const IORegistryEntry *entry, const char *key,
                                                 const void *caller)
{
    if (!entry || !caller || !muyu_fp_key_wanted(key) || !enabled()) {
        return nullptr;
    }
    const int isRoot = OSDynamicCast(IOPlatformExpertDevice, entry) != nullptr;
    const int pubEnabled = platformSerialEnabled() ? 1 : 0;
    if (muyu_fp_public_serial(key, isRoot, pubEnabled)) {
        return answer(MUYU_FP_SERIAL);
    }
    if (muyu_fp_public_mlb(key, isRoot, pubEnabled)) {
        return answer(MUYU_FP_MLB);
    }
    // Kext summary lookup takes a mutex; skip in non-preemptible context.
    if (!preemption_enabled()) {
        return nullptr;
    }
    OSKextLoadedKextSummary summary;
    if (OSKextGetLoadedKextSummaryForAddress(caller, &summary) != KERN_SUCCESS) {
        return nullptr;
    }
    const enum muyu_fp_answer kind = muyu_fp_answer_for(key, isRoot, summary.name, sizeof(summary.name));
    return kind == MUYU_FP_NONE ? nullptr : answer(kind);
}
#endif
