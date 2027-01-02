// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "../FairPlayIdentity.h"

namespace {

bool inAlphabet(uint8_t ch)
{
    return std::strchr(kMuyuFpSerialAlphabet, static_cast<char>(ch)) != nullptr &&
           ch != 'I' && ch != 'O';
}

}  // namespace

int main()
{
    // 1. Wanted key set.
    assert(muyu_fp_key_wanted("serial-number"));
    assert(muyu_fp_key_wanted("mlb-serial-number"));
    assert(muyu_fp_key_wanted("unique-device-id"));
    assert(muyu_fp_key_wanted("product-id"));
    assert(!muyu_fp_key_wanted("model"));
    assert(!muyu_fp_key_wanted("compatible"));
    assert(!muyu_fp_key_wanted(""));
    assert(!muyu_fp_key_wanted(nullptr));

    // 2. Public root serial/mlb exposure rules (unique-device-id and product-id NEVER public).
    assert(muyu_fp_public_serial("serial-number", 1, 1));
    assert(!muyu_fp_public_serial("serial-number", 0, 1));
    assert(!muyu_fp_public_serial("serial-number", 1, 0));
    assert(!muyu_fp_public_serial("unique-device-id", 1, 1));
    assert(!muyu_fp_public_serial("product-id", 1, 1));
    assert(!muyu_fp_public_serial(nullptr, 1, 1));

    assert(muyu_fp_public_mlb("mlb-serial-number", 1, 1));
    assert(!muyu_fp_public_mlb("mlb-serial-number", 0, 1));
    assert(!muyu_fp_public_mlb("mlb-serial-number", 1, 0));
    assert(!muyu_fp_public_mlb("unique-device-id", 1, 1));
    assert(!muyu_fp_public_mlb("product-id", 1, 1));
    assert(!muyu_fp_public_mlb(nullptr, 1, 1));

    // 3. Strict FairPlayIOKit bundle allow-list and bounded buffer checks.
    const char *fp = "com.apple.driver.FairPlayIOKit";
    char fpBuf[64]{};
    std::memcpy(fpBuf, fp, std::strlen(fp));
    assert(muyu_fp_answer_for("serial-number", 1, fpBuf, sizeof(fpBuf)) == MUYU_FP_SERIAL);
    assert(muyu_fp_answer_for("serial-number", 0, fpBuf, sizeof(fpBuf)) == MUYU_FP_NONE);
    assert(muyu_fp_answer_for("mlb-serial-number", 1, fpBuf, sizeof(fpBuf)) == MUYU_FP_MLB);
    assert(muyu_fp_answer_for("mlb-serial-number", 0, fpBuf, sizeof(fpBuf)) == MUYU_FP_NONE);
    assert(muyu_fp_answer_for("unique-device-id", 1, fpBuf, sizeof(fpBuf)) == MUYU_FP_DEVICE_ID);
    assert(muyu_fp_answer_for("unique-device-id", 0, fpBuf, sizeof(fpBuf)) == MUYU_FP_DEVICE_ID);
    assert(muyu_fp_answer_for("product-id", 1, fpBuf, sizeof(fpBuf)) == MUYU_FP_PRODUCT_ID);
    assert(muyu_fp_answer_for("product-id", 0, fpBuf, sizeof(fpBuf)) == MUYU_FP_PRODUCT_ID);
    assert(muyu_fp_answer_for("other-key", 1, fpBuf, sizeof(fpBuf)) == MUYU_FP_NONE);

    // Unterminated bundle buffer (capacity == strlen) must be rejected.
    assert(muyu_fp_answer_for("unique-device-id", 1, fp, std::strlen(fp)) == MUYU_FP_NONE);
    assert(muyu_fp_answer_for("unique-device-id", 1, fp, std::strlen(fp) + 1) == MUYU_FP_DEVICE_ID);
    assert(muyu_fp_answer_for("unique-device-id", 1, fp, 0) == MUYU_FP_NONE);
    assert(muyu_fp_answer_for("unique-device-id", 1, nullptr, 64) == MUYU_FP_NONE);
    assert(muyu_fp_answer_for(nullptr, 1, fpBuf, sizeof(fpBuf)) == MUYU_FP_NONE);

    // Prefix/suffix/other kexts must be rejected.
    assert(muyu_fp_answer_for("unique-device-id", 1, "com.apple.driver.FairPlayIOKit2", 64) == MUYU_FP_NONE);
    assert(muyu_fp_answer_for("unique-device-id", 1, "com.apple.driver.FairPlayIOKi", 64) == MUYU_FP_NONE);
    assert(muyu_fp_answer_for("product-id", 1, "com.apple.driver.MobileGestalt", 64) == MUYU_FP_NONE);

    // 4. K114cAP product-id identity guard.
    assert(muyu_fp_product_id_allowed(nullptr));
    assert(muyu_fp_product_id_allowed(""));
    assert(muyu_fp_product_id_allowed("K114cAP"));
    assert(!muyu_fp_product_id_allowed("Mac16,1"));
    assert(!muyu_fp_product_id_allowed("Mac17,9"));
    assert(sizeof(kMuyuFpProductIdK114cAP) == MUYU_FP_PRODUCT_ID_BYTES);

    // 5. Chip-id validation (reject null, short, oversized, all-zero).
    uint8_t zeros[16]{};
    uint8_t valid8[8]{0, 0, 0, 0, 0, 0, 0, 1};
    uint8_t valid32[32]{};
    valid32[31] = 0x42;
    assert(!muyu_fp_chip_id_valid(nullptr, 8));
    assert(!muyu_fp_chip_id_valid(valid8, 7));
    assert(!muyu_fp_chip_id_valid(valid32, 33));
    assert(!muyu_fp_chip_id_valid(zeros, sizeof(zeros)));
    assert(muyu_fp_chip_id_valid(valid8, sizeof(valid8)));
    assert(muyu_fp_chip_id_valid(valid32, sizeof(valid32)));

    // 6. Deterministic formatting of serial, MLB, and unique-device-id.
    uint8_t digest[32];
    for (unsigned i = 0; i < 32; ++i) {
        digest[i] = static_cast<uint8_t>(i * 11u + 3u);
    }
    uint8_t serial1[MUYU_FP_SERIAL_BYTES]{};
    uint8_t serial2[MUYU_FP_SERIAL_BYTES]{};
    std::memset(serial1, 0xff, sizeof(serial1));
    muyu_fp_serial_from_digest(digest, serial1);
    muyu_fp_serial_from_digest(digest, serial2);
    assert(std::memcmp(serial1, serial2, sizeof(serial1)) == 0);
    for (unsigned i = 0; i < MUYU_FP_SERIAL_CHARS; ++i) {
        assert(inAlphabet(serial1[i]));
    }
    for (unsigned i = MUYU_FP_SERIAL_CHARS; i < MUYU_FP_SERIAL_BYTES; ++i) {
        assert(serial1[i] == 0);
    }

    uint8_t mlb[MUYU_FP_MLB_BYTES]{};
    std::memset(mlb, 0xaa, sizeof(mlb));
    muyu_fp_mlb_from_digest(digest, mlb);
    for (unsigned i = 0; i < MUYU_FP_MLB_CHARS; ++i) {
        assert(inAlphabet(mlb[i]));
    }
    for (unsigned i = MUYU_FP_MLB_CHARS; i < MUYU_FP_MLB_BYTES; ++i) {
        assert(mlb[i] == 0);
    }

    uint8_t devId[MUYU_FP_DEVICE_ID_BYTES]{};
    muyu_fp_device_id_from_digest(digest, devId);
    assert(std::memcmp(devId, digest, MUYU_FP_DEVICE_ID_BYTES) == 0);

    // 7. Distinct labels & lengths.
    size_t lSerial = 0, lMlb = 0, lDev = 0, lNone = 99;
    const char *lblSerial = muyu_fp_label_for(MUYU_FP_SERIAL, &lSerial);
    const char *lblMlb = muyu_fp_label_for(MUYU_FP_MLB, &lMlb);
    const char *lblDev = muyu_fp_label_for(MUYU_FP_DEVICE_ID, &lDev);
    assert(lblSerial && lblMlb && lblDev);
    assert(std::strcmp(lblSerial, lblMlb) != 0);
    assert(std::strcmp(lblSerial, lblDev) != 0);
    assert(std::strcmp(lblMlb, lblDev) != 0);
    assert(muyu_fp_label_for(MUYU_FP_NONE, &lNone) == nullptr && lNone == 0);
    assert(muyu_fp_value_length(MUYU_FP_SERIAL) == 32u);
    assert(muyu_fp_value_length(MUYU_FP_MLB) == 32u);
    assert(muyu_fp_value_length(MUYU_FP_DEVICE_ID) == 16u);
    assert(muyu_fp_value_length(MUYU_FP_PRODUCT_ID) == 20u);
    assert(muyu_fp_value_length(MUYU_FP_NONE) == 0u);

    // Synthetic seed fits within chip-id seed buffer.
    assert(sizeof(kMuyuFpSyntheticSeed) - 1 <= MUYU_FP_MAX_CHIP_ID_BYTES);
    assert(sizeof(kMuyuFpSyntheticSeed) - 1 >= MUYU_FP_MIN_CHIP_ID_BYTES);

    std::printf("fairplay_identity_host: all passed\n");
    return 0;
}
