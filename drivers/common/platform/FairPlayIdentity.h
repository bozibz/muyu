// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding FairPlay-only device identity fallback helpers for SM8635 (muyu).
// Clean-room adapted from UniXNU-sheng/package/FairPlayIdentity.{h,cpp} (BSD-2-Clause-Patent).
// Derives deterministic serial-number, mlb-serial-number, and unique-device-id from
// SHA-256(domain-label || /chosen/unique-chip-id) (or an opt-in synthetic board seed when
// unique-chip-id is absent/zero and fp-synthetic-seed=1). No real personal serials or secrets
// are embedded. product-id is the public K114cAP model constant (Mac17,11) and stays strictly
// FairPlayIOKit-only so MobileGestalt never enables XDR HDR on non-XDR LCD panels.
#ifndef MUYU_FAIRPLAY_IDENTITY_H
#define MUYU_FAIRPLAY_IDENTITY_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

enum {
    MUYU_FP_SERIAL_BYTES = 32,     // Mac serial-number: 10 ASCII chars, zero-padded to 32 bytes
    MUYU_FP_SERIAL_CHARS = 10,
    MUYU_FP_MLB_BYTES = 32,        // Mac mlb-serial-number: 17 ASCII chars, zero-padded to 32 bytes
    MUYU_FP_MLB_CHARS = 17,
    MUYU_FP_DEVICE_ID_BYTES = 16,  // /chosen unique-device-id
    MUYU_FP_PRODUCT_ID_BYTES = 20, // /product product-id: FairPlayIOKit requires exactly 20 bytes
    MUYU_FP_MIN_CHIP_ID_BYTES = 8,
    MUYU_FP_MAX_CHIP_ID_BYTES = 32,
};

enum muyu_fp_answer {
    MUYU_FP_NONE = 0,
    MUYU_FP_SERIAL = 1,
    MUYU_FP_DEVICE_ID = 2,
    MUYU_FP_PRODUCT_ID = 3,
    MUYU_FP_MLB = 4,
    MUYU_FP_ANSWER_COUNT = 5,
};

static const char kMuyuFpBundle[] = "com.apple.driver.FairPlayIOKit";
static const char kMuyuFpSerialLabel[] = "Muyu FairPlay serial-number v1";
static const char kMuyuFpMlbLabel[] = "Muyu FairPlay mlb-serial-number v1";
static const char kMuyuFpDeviceIdLabel[] = "Muyu FairPlay unique-device-id v1";
static const char kMuyuFpSyntheticSeed[] = "muyu-sm8635-synthetic-fp-seed-v1";

// Public K114cAP model identifier constant (Mac17,11). Model constant, not device identity.
// Served strictly to FairPlayIOKit so MobileGestalt does not turn on full HDR for LCD panels.
static const uint8_t kMuyuFpProductIdK114cAP[MUYU_FP_PRODUCT_ID_BYTES] = {
    0xd7, 0xd8, 0xc5, 0x29, 0xda, 0x92, 0xe0, 0x37, 0xb5, 0xc4,
    0xef, 0x4d, 0x7b, 0x51, 0x76, 0x5b, 0x65, 0x7f, 0x1d, 0xe5,
};

// Crockford-style alphanumeric alphabet (0-9, A-Z without I and O; 34 symbols).
static const char kMuyuFpSerialAlphabet[] = "0123456789ABCDEFGHJKLMNPQRSTUVWXYZ";

static inline int muyu_fp_key_wanted(const char *key)
{
    return key && (!strcmp(key, "serial-number") || !strcmp(key, "mlb-serial-number") ||
                   !strcmp(key, "unique-device-id") || !strcmp(key, "product-id"));
}

// When platform-serial=1 (default on macOS), allow root IOPlatformExpertDevice lookups
// of serial-number and mlb-serial-number so XNU publishes IOPlatformSerialNumber and
// IODeviceTree:/ mlb-serial-number for apsd/IDS/iCloud validation.
// unique-device-id and product-id remain strictly FairPlayIOKit-only.
static inline int muyu_fp_public_serial(const char *key, int entry_is_root, int platform_serial_enabled)
{
    return platform_serial_enabled != 0 && entry_is_root != 0 && key && !strcmp(key, "serial-number");
}

static inline int muyu_fp_public_mlb(const char *key, int entry_is_root, int platform_serial_enabled)
{
    return platform_serial_enabled != 0 && entry_is_root != 0 && key && !strcmp(key, "mlb-serial-number");
}

// Allow K114cAP product-id only when /product identity is absent (default Mac17,11) or K114cAP.
static inline int muyu_fp_product_id_allowed(const char *dt_target_sub_type)
{
    return !dt_target_sub_type || dt_target_sub_type[0] == '\0' || !strcmp(dt_target_sub_type, "K114cAP");
}

// Check whether a candidate chip-id byte buffer is valid (8..32 bytes and not all zeros).
static inline int muyu_fp_chip_id_valid(const uint8_t *bytes, size_t len)
{
    if (!bytes || len < MUYU_FP_MIN_CHIP_ID_BYTES || len > MUYU_FP_MAX_CHIP_ID_BYTES) {
        return 0;
    }
    uint8_t nonzero = 0;
    for (size_t i = 0; i < len; ++i) {
        nonzero |= bytes[i];
    }
    return nonzero != 0;
}

// Answer selection for a DT property miss on an entry (root or non-root) requested by a caller
// belonging to kext BUNDLE (bounded buffer of CAPACITY bytes; NULL when not in a loaded kext).
static inline enum muyu_fp_answer muyu_fp_answer_for(const char *key, int entry_is_root,
                                                     const char *bundle, size_t capacity)
{
    if (!key || !bundle || capacity == 0) {
        return MUYU_FP_NONE;
    }
    const size_t want = sizeof(kMuyuFpBundle) - 1;
    size_t length = 0;
    while (length < capacity && bundle[length]) {
        ++length;
    }
    if (length == capacity || length != want || memcmp(bundle, kMuyuFpBundle, want) != 0) {
        return MUYU_FP_NONE;
    }
    if (!strcmp(key, "serial-number")) {
        return entry_is_root ? MUYU_FP_SERIAL : MUYU_FP_NONE;
    }
    if (!strcmp(key, "mlb-serial-number")) {
        return entry_is_root ? MUYU_FP_MLB : MUYU_FP_NONE;
    }
    if (!strcmp(key, "unique-device-id")) {
        return MUYU_FP_DEVICE_ID;
    }
    if (!strcmp(key, "product-id")) {
        return MUYU_FP_PRODUCT_ID;
    }
    return MUYU_FP_NONE;
}

static inline void muyu_fp_serial_from_digest(const uint8_t digest[32], uint8_t out[MUYU_FP_SERIAL_BYTES])
{
    const size_t alpha_len = sizeof(kMuyuFpSerialAlphabet) - 1;
    memset(out, 0, MUYU_FP_SERIAL_BYTES);
    for (unsigned i = 0; i < MUYU_FP_SERIAL_CHARS; ++i) {
        out[i] = (uint8_t)kMuyuFpSerialAlphabet[digest[i] % alpha_len];
    }
}

static inline void muyu_fp_mlb_from_digest(const uint8_t digest[32], uint8_t out[MUYU_FP_MLB_BYTES])
{
    const size_t alpha_len = sizeof(kMuyuFpSerialAlphabet) - 1;
    memset(out, 0, MUYU_FP_MLB_BYTES);
    for (unsigned i = 0; i < MUYU_FP_MLB_CHARS; ++i) {
        out[i] = (uint8_t)kMuyuFpSerialAlphabet[digest[i] % alpha_len];
    }
}

static inline void muyu_fp_device_id_from_digest(const uint8_t digest[32], uint8_t out[MUYU_FP_DEVICE_ID_BYTES])
{
    memcpy(out, digest, MUYU_FP_DEVICE_ID_BYTES);
}

static inline const char *muyu_fp_label_for(enum muyu_fp_answer kind, size_t *len_out)
{
    switch (kind) {
    case MUYU_FP_SERIAL:
        if (len_out) *len_out = sizeof(kMuyuFpSerialLabel) - 1;
        return kMuyuFpSerialLabel;
    case MUYU_FP_MLB:
        if (len_out) *len_out = sizeof(kMuyuFpMlbLabel) - 1;
        return kMuyuFpMlbLabel;
    case MUYU_FP_DEVICE_ID:
        if (len_out) *len_out = sizeof(kMuyuFpDeviceIdLabel) - 1;
        return kMuyuFpDeviceIdLabel;
    default:
        if (len_out) *len_out = 0;
        return nullptr;
    }
}

static inline unsigned muyu_fp_value_length(enum muyu_fp_answer kind)
{
    switch (kind) {
    case MUYU_FP_SERIAL:
        return MUYU_FP_SERIAL_BYTES;
    case MUYU_FP_MLB:
        return MUYU_FP_MLB_BYTES;
    case MUYU_FP_DEVICE_ID:
        return MUYU_FP_DEVICE_ID_BYTES;
    case MUYU_FP_PRODUCT_ID:
        return MUYU_FP_PRODUCT_ID_BYTES;
    default:
        return 0;
    }
}

#endif
